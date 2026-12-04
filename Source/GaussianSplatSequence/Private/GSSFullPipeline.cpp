// Copyright (c) GaussianSplatSequence contributors. MIT License.
//
// "Run Full Pipeline": export cameras -> render with Movie Render Queue -> depth to point clouds ->
// LichtFeld training. Rendering is asynchronous (PIE executor), so the remaining steps are chained
// from the executor's finished callback.

#include "GSSPipeline.h"
#include "GSSSettings.h"

#include "Containers/Ticker.h"
#include "Editor.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/FileManager.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "Misc/DateTime.h"
#include "Misc/Paths.h"
#include "MoviePipelineExecutor.h"
#include "MoviePipelineOutputSetting.h"
#include "MoviePipelinePrimaryConfig.h"
#include "MoviePipelineQueue.h"
#include "MoviePipelineQueueSubsystem.h"
#include "MoviePipelineSetting.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"
#include "Widgets/Notifications/SNotificationList.h"

namespace
{
	const TCHAR* DepthMaterialPath = TEXT("/MovieRenderPipeline/Materials/MovieRenderQueue_WorldDepth.MovieRenderQueue_WorldDepth");

	struct FFullPipelineState
	{
		bool bRunning = false;
		int32 FirstFrame = 0;
		FString RenderDir;
		TStrongObjectPtr<UMoviePipelineQueue> QueueBackup;
	};
	FFullPipelineState GState;

	void Notify(const FGSSResult& Result)
	{
		UE_LOG(LogGaussianSplatSequence, Display, TEXT("[Full Pipeline] %s"), *Result.Message);
		FNotificationInfo Info(FText::FromString(TEXT("Gaussian Splat Sequence: ") + Result.Message));
		Info.ExpireDuration = Result.bSuccess ? 6.0f : 15.0f;
		Info.bFireAndForget = true;
		if (TSharedPtr<SNotificationItem> Item = FSlateNotificationManager::Get().AddNotification(Info))
		{
			Item->SetCompletionState(Result.bSuccess ? SNotificationItem::CS_Success : SNotificationItem::CS_Fail);
		}
	}

	FString OutputRoot(const UGSSSettings& Settings)
	{
		FString Root = Settings.OutputDirectory.Path;
		if (!Root.IsEmpty() && FPaths::IsRelative(Root))
		{
			Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), Root);
		}
		FPaths::NormalizeDirectoryName(Root);
		return Root;
	}

	// Classes of the Movie Render Queue plugin are looked up by name so the plugin does not need the
	// headers/modules of the render pass and output implementations.
	UClass* FindClassByName(const TCHAR* Name)
	{
		return FindFirstObject<UClass>(Name, EFindFirstObjectOptions::NativeFirst);
	}

	UMoviePipelineSetting* FindOrAddEnabledSetting(UMoviePipelinePrimaryConfig* Config, UClass* Class)
	{
		if (!Config || !Class)
		{
			return nullptr;
		}
		UMoviePipelineSetting* Setting = Config->FindOrAddSettingByClass(Class, /*bIncludeDisabledSettings*/ true);
		if (Setting)
		{
			Setting->SetIsEnabled(true);
		}
		return Setting;
	}

	// Enables (or adds) MovieRenderQueue_WorldDepth in the deferred pass' AdditionalPostProcessMaterials.
	bool EnsureDepthPass(UMoviePipelinePrimaryConfig* Config, FString& OutError)
	{
		UClass* DeferredClass = FindClassByName(TEXT("MoviePipelineDeferredPassBase"));
		UMoviePipelineSetting* Pass = FindOrAddEnabledSetting(Config, DeferredClass);
		FArrayProperty* ArrayProp = DeferredClass ? FindFProperty<FArrayProperty>(DeferredClass, TEXT("AdditionalPostProcessMaterials")) : nullptr;
		FStructProperty* Inner = ArrayProp ? CastField<FStructProperty>(ArrayProp->Inner) : nullptr;
		FBoolProperty* EnabledProp = Inner ? FindFProperty<FBoolProperty>(Inner->Struct, TEXT("bEnabled")) : nullptr;
		FSoftObjectProperty* MaterialProp = Inner ? FindFProperty<FSoftObjectProperty>(Inner->Struct, TEXT("Material")) : nullptr;
		if (!Pass || !EnabledProp || !MaterialProp)
		{
			OutError = TEXT("Could not configure the depth pass automatically. Add 'MovieRenderQueue_WorldDepth' to the Deferred Rendering pass of your render preset and disable Auto Configure Render.");
			return false;
		}

		FScriptArrayHelper Helper(ArrayProp, ArrayProp->ContainerPtrToValuePtr<void>(Pass));
		for (int32 Index = 0; Index < Helper.Num(); ++Index)
		{
			uint8* Element = Helper.GetRawPtr(Index);
			if (MaterialProp->GetPropertyValue_InContainer(Element).ToSoftObjectPath().ToString().Contains(TEXT("MovieRenderQueue_WorldDepth")))
			{
				EnabledProp->SetPropertyValue_InContainer(Element, true);
				return true;
			}
		}
		const int32 NewIndex = Helper.AddValue();
		uint8* Element = Helper.GetRawPtr(NewIndex);
		MaterialProp->SetPropertyValue_InContainer(Element, FSoftObjectPtr(FSoftObjectPath(DepthMaterialPath)));
		EnabledProp->SetPropertyValue_InContainer(Element, true);
		return true;
	}

	// PNG for the beauty (training images), single-layer EXR for the depth.
	bool EnsureOutputs(UMoviePipelinePrimaryConfig* Config, FString& OutError)
	{
		UMoviePipelineSetting* Png = FindOrAddEnabledSetting(Config, FindClassByName(TEXT("MoviePipelineImageSequenceOutput_PNG")));
		UMoviePipelineSetting* Exr = FindOrAddEnabledSetting(Config, FindClassByName(TEXT("MoviePipelineImageSequenceOutput_EXR")));
		if (!Png || !Exr)
		{
			OutError = TEXT("Could not add PNG/EXR outputs to the render job. Add them to your render preset and disable Auto Configure Render.");
			return false;
		}
		if (FBoolProperty* Multilayer = FindFProperty<FBoolProperty>(Exr->GetClass(), TEXT("bMultilayer")))
		{
			Multilayer->SetPropertyValue_InContainer(Exr, false);
		}
		return true;
	}

	// Finds the beauty and depth files of one frame in the render folder and turns them into
	// {frame} patterns for the converter. File names follow "{render_pass}.{frame_number}".
	bool DiscoverRenderPatterns(const UGSSSettings& Settings, const FString& Dir, int32 Frame,
		FString& OutColor, FString& OutDepth, FString& OutError)
	{
		const FString Token = FString::Printf(TEXT(".%0*d."), Settings.FramePadding, Frame);
		TArray<FString> Files;
		IFileManager::Get().FindFiles(Files, *(Dir / TEXT("*")), /*Files*/ true, /*Directories*/ false);

		FString Depth;
		FString Color;
		int32 ColorRank = MAX_int32;
		for (const FString& File : Files)
		{
			if (!File.Contains(Token))
			{
				continue;
			}
			const FString Ext = FPaths::GetExtension(File).ToLower();
			if (!Settings.DepthPassMatch.IsEmpty() && File.Contains(Settings.DepthPassMatch))
			{
				if (Ext == TEXT("exr"))
				{
					Depth = File;
				}
				continue;
			}
			int32 Rank = Ext == TEXT("png") ? 0 : (Ext == TEXT("jpg") || Ext == TEXT("jpeg")) ? 1 : Ext == TEXT("exr") ? 2 : MAX_int32;
			if (Rank != MAX_int32 && !File.Contains(TEXT("FinalImage")))
			{
				Rank += 10; // other passes (motion vectors, ...) only as a fallback
			}
			if (Rank < ColorRank)
			{
				ColorRank = Rank;
				Color = File;
			}
		}

		if (Depth.IsEmpty() || Color.IsEmpty())
		{
			OutError = FString::Printf(TEXT("Rendered frame %d not found in %s (beauty: %s, depth EXR containing '%s': %s)."),
				Frame, *Dir, Color.IsEmpty() ? TEXT("missing") : *Color, *Settings.DepthPassMatch, Depth.IsEmpty() ? TEXT("missing") : *Depth);
			return false;
		}

		auto ToPattern = [&Token, &Dir](const FString& Name)
		{
			const int32 Pos = Name.Find(Token, ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			return Dir / (Name.Left(Pos) + TEXT(".{frame}.") + Name.RightChop(Pos + Token.Len()));
		};
		OutColor = ToPattern(Color);
		OutDepth = ToPattern(Depth);
		return true;
	}

	void RestoreQueue()
	{
		UMoviePipelineQueueSubsystem* Subsystem = GEditor ? GEditor->GetEditorSubsystem<UMoviePipelineQueueSubsystem>() : nullptr;
		if (Subsystem && GState.QueueBackup.IsValid())
		{
			Subsystem->GetQueue()->CopyFrom(GState.QueueBackup.Get());
		}
		GState.QueueBackup.Reset();
	}

	void ContinueAfterRender()
	{
		UGSSSettings* Settings = UGSSSettings::Get();

		FString ColorPattern;
		FString DepthPattern;
		FString Error;
		if (!DiscoverRenderPatterns(*Settings, GState.RenderDir, GState.FirstFrame, ColorPattern, DepthPattern, Error))
		{
			Notify(FGSSResult::Error(Error));
			return;
		}
		// Remember the patterns, so the single steps in the panel work on the rendered files too.
		Settings->ColorImagePattern = ColorPattern;
		Settings->DepthExrPattern = DepthPattern;
		Settings->RenderFrameOffset = 0;
		Settings->SaveConfig();

		Notify(FGSSResult::Ok(TEXT("Render finished. Converting depth to point clouds...")));
		const FGSSResult Converted = GSSPipeline::ConvertDepthForAllFrames(*Settings);
		if (!Converted.bSuccess)
		{
			Notify(Converted);
			return;
		}

		const FGSSResult Training = GSSPipeline::LaunchTraining(*Settings);
		Notify(Training.bSuccess
			? FGSSResult::Ok(FString::Printf(TEXT("%s Training started - the splats will appear in %s"),
				*Converted.Message, *(OutputRoot(*Settings) / Settings->TrainedSubfolder)))
			: Training);
	}

	void OnRenderFinished(UMoviePipelineExecutorBase* Executor, bool bSuccess)
	{
		GState.bRunning = false;
		RestoreQueue();
		if (!bSuccess)
		{
			Notify(FGSSResult::Error(TEXT("Movie Render Queue failed or was cancelled - see the Output Log (LogMovieRenderPipeline).")));
			return;
		}
		// Continue on the next tick, after the executor has fully shut down PIE.
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float)
		{
			ContinueAfterRender();
			return false;
		}));
	}

	// Removes frame datasets that were not written by this run (e.g. a longer range from an earlier run),
	// so conversion and training only see the current sequence.
	void RemoveStaleFrameFolders(const UGSSSettings& Settings, const FDateTime& RunStart)
	{
		for (const TPair<int32, FString>& Frame : GSSPipeline::FindFrameFolders(Settings))
		{
			const FString ImagesTxt = Frame.Value / TEXT("sparse") / TEXT("0") / TEXT("images.txt");
			if (IFileManager::Get().GetTimeStamp(*ImagesTxt) < RunStart)
			{
				UE_LOG(LogGaussianSplatSequence, Display, TEXT("Removing stale frame dataset %s"), *Frame.Value);
				IFileManager::Get().DeleteDirectory(*Frame.Value, /*RequireExists*/ false, /*Tree*/ true);
			}
		}
	}
}

bool GSSPipeline::IsFullPipelineRunning()
{
	return GState.bRunning;
}

FGSSResult GSSPipeline::RunFullPipeline(const UGSSSettings& Settings)
{
	if (GState.bRunning)
	{
		return FGSSResult::Error(TEXT("The full pipeline is already running."));
	}
	const FString Root = OutputRoot(Settings);
	if (Root.IsEmpty())
	{
		return FGSSResult::Error(TEXT("Set an Output Directory first."));
	}
	if (Settings.LichtFeldExecutable.FilePath.IsEmpty() || !FPaths::FileExists(FPaths::ConvertRelativePathToFull(Settings.LichtFeldExecutable.FilePath)))
	{
		return FGSSResult::Error(TEXT("Set a valid LichtFeld Studio executable first."));
	}
	UMoviePipelineQueueSubsystem* Subsystem = GEditor ? GEditor->GetEditorSubsystem<UMoviePipelineQueueSubsystem>() : nullptr;
	if (!Subsystem)
	{
		return FGSSResult::Error(TEXT("Movie Render Queue is not available (enable the Movie Render Queue plugin)."));
	}
	if (Subsystem->IsRendering())
	{
		return FGSSResult::Error(TEXT("Movie Render Queue is already rendering."));
	}
	ULevelSequence* Sequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	UWorld* World = GEditor->GetEditorWorldContext().World();
	if (!Sequence || !World)
	{
		return FGSSResult::Error(TEXT("Open the level sequence of your shot in Sequencer first."));
	}
	if (!Settings.bUseSequencePlaybackRange)
	{
		UE_LOG(LogGaussianSplatSequence, Warning, TEXT("Full pipeline: Movie Render Queue renders the whole playback range; only the exported frames are converted and trained."));
	}

	// ---- 1. cameras
	const FDateTime RunStart = FDateTime::UtcNow();
	const FGSSResult Exported = ExportCameraSequence(Settings);
	if (!Exported.bSuccess)
	{
		return Exported;
	}
	RemoveStaleFrameFolders(Settings, RunStart - FTimespan::FromSeconds(2.0));
	const TArray<TPair<int32, FString>> Frames = FindFrameFolders(Settings);
	if (Frames.Num() == 0)
	{
		return FGSSResult::Error(TEXT("No frames were exported."));
	}

	// ---- 2. render job (the user's queue is backed up and restored afterwards)
	GState.RenderDir = Root / Settings.RenderSubfolder;
	IFileManager::Get().DeleteDirectory(*GState.RenderDir, false, true);
	IFileManager::Get().MakeDirectory(*GState.RenderDir, true);

	UMoviePipelineQueue* Queue = Subsystem->GetQueue();
	GState.QueueBackup.Reset(NewObject<UMoviePipelineQueue>(GetTransientPackage()));
	GState.QueueBackup->CopyFrom(Queue);
	Queue->DeleteAllJobs();

	UMoviePipelineExecutorJob* Job = Queue->AllocateNewJob(UMoviePipelineExecutorJob::StaticClass());
	Job->JobName = TEXT("GaussianSplatSequence");
	Job->SetSequence(FSoftObjectPath(Sequence));
	Job->Map = FSoftObjectPath(World);
	if (UMoviePipelinePrimaryConfig* Preset = Cast<UMoviePipelinePrimaryConfig>(Settings.RenderPreset.LoadSynchronous()))
	{
		Job->SetConfiguration(Preset);
	}
	UMoviePipelinePrimaryConfig* Config = Job->GetConfiguration();

	UMoviePipelineOutputSetting* Output = Cast<UMoviePipelineOutputSetting>(
		Config->FindOrAddSettingByClass(UMoviePipelineOutputSetting::StaticClass()));
	Output->OutputDirectory.Path = GState.RenderDir;
	Output->FileNameFormat = TEXT("{render_pass}.{frame_number}");
	Output->OutputResolution = FIntPoint(Settings.ImageWidth, Settings.ImageHeight);
	Output->ZeroPadFrameNumbers = Settings.FramePadding;
	Output->FrameNumberOffset = 0;
	Output->bOverrideExistingOutput = true;

	FString Error;
	if (Settings.bAutoConfigureRender && (!EnsureDepthPass(Config, Error) || !EnsureOutputs(Config, Error)))
	{
		RestoreQueue();
		return FGSSResult::Error(Error);
	}

	// ---- 3. render; conversion and training continue in OnRenderFinished
	UClass* PIEExecutorClass = FindClassByName(TEXT("MoviePipelinePIEExecutor"));
	UMoviePipelineExecutorBase* Executor = PIEExecutorClass ? Subsystem->RenderQueueWithExecutor(PIEExecutorClass) : nullptr;
	if (!Executor)
	{
		RestoreQueue();
		return FGSSResult::Error(TEXT("Could not start Movie Render Queue."));
	}
	GState.bRunning = true;
	GState.FirstFrame = Frames[0].Key;
	Executor->OnExecutorFinished().AddStatic(&OnRenderFinished);

	return FGSSResult::Ok(FString::Printf(TEXT("%s Rendering %d frame(s) with Movie Render Queue - depth conversion and LichtFeld training start automatically afterwards."),
		*Exported.Message, Frames.Num()));
}
