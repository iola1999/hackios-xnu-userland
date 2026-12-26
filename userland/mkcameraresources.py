#!/usr/bin/env python3
"""Stage iOS's CMCapture.framework/V57 with the camera features that need an iPhone's ISP or ANE turned off.

init.c mounts the result in place of iOS's V57 directory. This phone's capture service gives processed
frames only, and the capture graph or photo coordinator fails when the resources claim one of these:
- SmartStyleRenderingSupported, SemanticRenderingSupported: CMCapture asks the capture stream's Metadata
  output for semantic masks, which the ISP of an iPhone makes.
- softISPSupported (the device's), ConfigureForSoftISPSupport (a format's): the source node gets a still
  image sensor raw output (the stream's StillImageRaw) for the software ISP of the photo pipeline, which
  takes compressed Bayer frames the stream does not have.
- SWFRSupported, SWFRVersion, DigitalFlashSupported, DigitalFlashRawNightModeSupported,
  ConfigureForDigitalFlashSupport: PhotonicEngine initializes CMISoftwareFlashRenderingProcessorV2 for
  synthetic ISP flash tone transfer; hardware LED flash via /dev/annibale-torch remains enabled.
- VideoSTFSupported, VideoSTFMetadataEnabled, VideoSTFMetadataSupported: STFTemporalStabilization
  requires Apple's Cinematic Video 64-slice 3D LUT argument-buffer pipeline.
- stillImageDepthDataType, SupportedDepthDataFormats, DepthDataFormats, DepthCompanionFormat,
  ConfigureForDepthDataDelivery, ZeroShutterLagWithDepthSupported, PortraitAutoSuggestSupported,
  StudioLightingSupported, StudioAndContourPreviewRenderingSupported, StagePreviewRenderingSupported:
  Front Ultra Wide claims ANE monocular depth and Portrait Lighting without E5 segmentation networks,
  making BWVideoDepthConfiguration return nil and BWGraph raise on a nil BWVideoDepthNode.
- ZeroShutterLagSupported, IrisSupported, IrisVideoStabilizationSupported: ZSL time-machine waits on
  ISP motion metadata and Live Photo preroll waits on BWIrisStagingNode before firing the still shutter.
- smartCameraSupported, LensSmudgeDetectionSupported, geometricDistortionCorrection,
  geometricDistortionCorrectionForSmartCropEnabled, IntelligentDistortionCorrectionSupported:
  SmartCamera, SmudgeNet, and PhotonicEngine IDC (0->15) load H18-only E5 bundles
  (smartcam_5_2_0, smudgenet-v1, personsemantics-preview-lowfps) through BWE5InferenceProvider,
  failing at m:263 (-31710) and cascading to -16808 without an Apple H18 ANE.
- cinematicAudioCaptureSupported: Spatial Audio / Audio Mix capture requires an iPhone 4-mic
  studio array and Apple ANE/E5RT for SoundAnalysis AudioRemix; K90 has a single main mic and
  no Apple ANE, so SoundAnalysis errors out and triggers AudioRemixSubscriber's re-entrant
  dispatch_sync trap in cameracaptured when switching to Video mode.
- Variants, 7MP-10Bit: V57 device format Variants entries advertise only 10-bit HDR video
  formats ('x420', 'x422'), which make Camera enter 10-bit HDR Video mode by default and render
  preview surfaces into 2-plane 'p420' (MTLPixelFormat 546) that backboardd's Metal layer
  rejects; K90's ISP outputs 8-bit SDR only.
- HEVCPreferred: AVCaptureDeviceCommonSettings.HEVCPreferred defaults Camera video recording to
  HEVC ('hvc1') on CPU software VCPHEVC, which cannot sustain real-time 1080p capture; setting
  it to False keeps Camera on H.264 ('avc1') so SM8750 Iris hardware encoding handles recording.
- UsesQuantizationScalingMatrix_H264_Steep_16_48: AVH264Settings requests Apple AVE2's custom
  steep quantization scaling matrix preset and scales bitrate tables for it; SM8750 Iris H.264
  uses standard quantization matrices.
"""

import argparse
from pathlib import Path
import plistlib
import shutil

ISP_FEATURES = (
    "SmartStyleRenderingSupported", "SemanticRenderingSupported",
    "softISPSupported", "ConfigureForSoftISPSupport",
    "SWFRSupported", "DigitalFlashSupported", "DigitalFlashRawNightModeSupported",
    "ConfigureForDigitalFlashSupport",
    "DeepFusionSupported", "DeferredPhotoProcessingSupported",
    "LearnedFusionSupported", "LearnedNRSupported", "LearnedHRNRSupported",
    "StillImageGGMSupported", "SISSupported", "SushiRawSupported",
    "VideoSTFSupported", "VideoSTFMetadataEnabled", "VideoSTFMetadataSupported",
    "ConfigureForDepthDataDelivery", "ZeroShutterLagWithDepthSupported",
    "PortraitAutoSuggestSupported", "PortraitAutoSuggestEnabled",
    "BackgroundBlurSupported", "BackgroundReplacementSupported", "ReactionEffectsSupported",
    "StudioLightingSupported",
    "StudioAndContourPreviewRenderingSupported", "StagePreviewRenderingSupported",
    "ZeroShutterLagSupported", "IrisSupported", "IrisVideoStabilizationSupported",
    "smartCameraSupported", "LensSmudgeDetectionSupported",
    "geometricDistortionCorrection", "geometricDistortionCorrectionForSmartCropEnabled",
    "IntelligentDistortionCorrectionSupported",
    "cinematicAudioCaptureSupported",
    "HEVCPreferred",
    "UsesQuantizationScalingMatrix_H264_Steep_16_48",
)
OMITTED_KEYS = (
    "stillImageDepthDataType", "SupportedDepthDataFormats",
    "DepthDataFormats", "DepthCompanionFormat", "DepthDataDeliveryConfigurations",
    "MonocularStreamingDepth", "PortraitAutoSuggest",
    "PortraitSceneMonitoringParameters", "PortraitSceneMonitoringParametersByZoomFactor",
    "PersonSemantics", "SWFRVersion",
    "ColorConstancyVersion", "ColourConstancyParameters",
    "SmartStyleRenderingVersion", "SemanticRenderingVersion",
    "SemanticDevelopmentVersion", "SubjectRelightingPreviewVersion",
    "SupportedSemanticSegmentationMatteURNs",
    "Variants", "7MP-10Bit",
)


def without_isp_features(value):
    if isinstance(value, dict):
        return {
            k: (False if k in ISP_FEATURES else without_isp_features(v))
            for k, v in value.items()
            if k not in OMITTED_KEYS
        }
    if isinstance(value, list):
        return [without_isp_features(v) for v in value]
    return value


def stage(source, output):
    if output.exists():
        shutil.rmtree(output)
    output.mkdir(parents=True, mode=0o755)
    for path in sorted(source.iterdir()):
        data = path.read_bytes()
        if path.suffix == ".plist":
            value = plistlib.loads(data)
            wanted = without_isp_features(value)
            if wanted != value:
                # sorted keys, as every property list of the root image: tools/release/localfiles.py
                # makes this file again from iOS's and has to arrive at the same bytes
                data = plistlib.dumps(wanted, fmt=plistlib.FMT_BINARY)
        target = output / path.name
        target.write_bytes(data)
        target.chmod(0o644)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="iOS's CMCapture.framework/V57")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        stage(args.source, args.output)
    except (OSError, plistlib.InvalidFileException) as error:
        parser.exit(1, f"mkcameraresources.py: {error}\n")


if __name__ == "__main__":
    main()
