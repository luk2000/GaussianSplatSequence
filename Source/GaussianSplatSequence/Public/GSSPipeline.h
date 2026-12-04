// Copyright (c) GaussianSplatSequence contributors. MIT License.

#pragma once

#include "CoreMinimal.h"
#include "GSSMath.h"

class UGSSSettings;

DECLARE_LOG_CATEGORY_EXTERN(LogGaussianSplatSequence, Log, All);

/** Result of a pipeline step, shown in the panel and the log. */
struct FGSSResult
{
	bool bSuccess = false;
	FString Message;

	static FGSSResult Ok(const FString& InMessage) { return FGSSResult{ true, InMessage }; }
	static FGSSResult Error(const FString& InMessage) { return FGSSResult{ false, InMessage }; }
};

/**
 * Editor-side pipeline:
 *   1. ExportCurrentCamera / ExportCameraSequence -> <Output>/<frame>/sparse/0/{cameras,images}.txt
 *   2. ConvertDepth*                               -> <Output>/<frame>/images/<frame>.png + sparse/0/points3D.txt
 *   3. WriteTrainingScript / LaunchTraining        -> LichtFeld Studio, one splat per frame
 */
namespace GSSPipeline
{
	/** Camera of the current editor state (current Sequencer frame, if a sequence is open). */
	FGSSResult ExportCurrentCamera(const UGSSSettings& Settings);

	/** Steps the open level sequence through its frames and exports one COLMAP dataset per frame. */
	FGSSResult ExportCameraSequence(const UGSSSettings& Settings);

	/**
	 * Converts the depth EXR of one exported frame folder into points3D (+ copies the beauty image).
	 * DepthScale multiplies every depth (relative depth mode). < 0 = automatic: 1, or - with Relative Depth
	 * enabled - this frame's own reference mapped to Relative Depth Target.
	 */
	FGSSResult ConvertDepthForFrame(const UGSSSettings& Settings, const FString& FrameDir, int32 FrameNumber, double DepthScale = -1.0);

	/** Runs ConvertDepthForFrame for every exported frame folder under the output directory. */
	FGSSResult ConvertDepthForAllFrames(const UGSSSettings& Settings);

	/** Writes <Output>/train_lichtfeld.(bat|sh) that trains every frame sequentially. */
	FGSSResult WriteTrainingScript(const UGSSSettings& Settings, FString& OutScriptPath);

	/** Writes the script and starts it in a separate console. */
	FGSSResult LaunchTraining(const UGSSSettings& Settings);

	/**
	 * One click: export the camera sequence, render it with Movie Render Queue (beauty + depth),
	 * convert depth to point clouds and start LichtFeld training. Returns once rendering has started;
	 * the remaining steps run automatically when the render finishes (progress via notifications).
	 */
	FGSSResult RunFullPipeline(const UGSSSettings& Settings);

	bool IsFullPipelineRunning();

	/** Frame folders (<prefix><number>) found under the output directory, sorted by frame. */
	TArray<TPair<int32, FString>> FindFrameFolders(const UGSSSettings& Settings);

	FString MakeFrameName(const UGSSSettings& Settings, int32 FrameNumber);
	FString ResolveRenderPattern(const UGSSSettings& Settings, const FString& Pattern, int32 FrameNumber);
}
