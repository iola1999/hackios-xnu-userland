/*
 * Native VideoToolbox encoder plugin installed at
 * /System/Library/VideoEncoders/H264H7.videoencoder.
 *
 * 23G90 VideoToolbox probes this path directly (dlopen + dlsym("H264H7EncoderRegister"))
 * inside every process that enumerates or opens video encoders, so cameracaptured,
 * videocodecd, mediaplaybackd, replayd, airplayd, avconferenced, and third-party apps
 * discover the SM8750 Iris hardware H.264 ('avc1') and CarPlay/AirPlay ('ftvc')
 * encoders natively without requiring DYLD_INSERT_LIBRARIES.
 */
#include <CoreMedia/CoreMedia.h>
#include <dispatch/dispatch.h>
#include <stdbool.h>
#include <unistd.h>

extern OSStatus annibale_register_avc(bool mirroring);
extern OSStatus annibale_register_ftvc(void);

#ifndef ANNIBALE_H264H7_HOST_TEST
static bool
annibale_h264h7_hw_available(void)
{
#ifdef ANNIBALE_OPENH264
	return true;
#else
	return access("/dev/annibale-iris", R_OK | W_OK) == 0;
#endif
}

__attribute__((visibility("default")))
void
H264H7EncoderRegister(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		if (!annibale_h264h7_hw_available()) {
			return;
		}
		(void)annibale_register_avc(false);
		(void)annibale_register_ftvc();
	});
}
#endif /* ANNIBALE_H264H7_HOST_TEST */
