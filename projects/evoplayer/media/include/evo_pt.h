/*
 * evo_pt.h - PS5 HDMI Audio Bitstream Passthrough
 *
 * Allows bitstream passthrough of Dolby Digital (AC-3), Dolby Digital Plus
 * (E-AC-3, including Atmos), DTS, and AAC directly over HDMI to AV receivers
 * and soundbars using libSceAudioOut's exclusive bitstream mode.
 *
 * Sequence:
 *   1. h = sceAudioOutExOpen(0xFF, mode);
 *   2. sceAudioOutExConfigureOutput(0, 0, mode, 1, 0);
 *   3. Feed IEC 61937 bursts via sceAudioOutOutput(h, grain);
 *   4. Drain: sceAudioOutOutput(h, NULL);
 *   5. Close: sceAudioOutExClose(h);
 *   6. Restore: sceAudioOutExConfigureOutput(0, 0, 0xFF, 0xFF, 0);
 */

#ifndef EVO_PT_H
#define EVO_PT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Test if HDMI sink EDID and codec support bitstream passthrough for a given FFmpeg AVCodecID.
 * Returns 1 if supported, 0 otherwise. */
int evo_pt_probe_sink_support(int av_codec_id);

/* Open the bitstream port for the given codec and switch HDMI audio mode.
 * profile and sample_rate are the stream's codecpar values. A DTS-HD stream (HRA, MA,
 * MA X) with a 48 kHz-family rate goes out whole when the sink lists DTS-HD; any
 * other DTS stream, or a sink that lists no DTS-HD or no formats at all, sends the
 * DTS core.
 * Returns port handle (>= 1) on success, or < 0 on failure. */
int evo_pt_open(int av_codec_id, int profile, int sample_rate);

/* Close the bitstream port, drain hardware queue, and restore normal HDMI PCM mode.
 * Blocks for about 1.2 s: the lead-out and the settle sleeps of the #47 recipe. */
void evo_pt_close(int handle);

/* #350: evo_pt_close() on its own thread, so a stop does not freeze the UI.
 * Falls back to closing in place if the thread cannot be started. */
void evo_pt_close_async(int handle);

/* #350: wait for a close started by evo_pt_close_async() to finish. Anything that
 * opens an audio port (a new file, the surround test) or leaves EVO calls this
 * first. Returns at once when no close is running. */
void evo_pt_wait_closed(void);

/* Reset/flush internal packet buffers and queued grains (on seek). */
void evo_pt_reset(void);

/* Feed an audio packet from demuxer into the passthrough pipeline.
 * Formats IEC 61937 bursts and chops them into port grains. */
int evo_pt_push_packet(const uint8_t *data, size_t size, int sample_rate, int channels);

/* Retrieve the next port grain ready for sceAudioOutOutput.
 * Returns 1 if grain available, 0 if queue empty. */
int evo_pt_pop_grain(uint8_t *out_grain, size_t grain_bytes);

/* Number of grains currently buffered. */
size_t evo_pt_queued_grains(void);

/* Check if bitstream passthrough is currently active. */
int evo_pt_is_active(void);

/* Properties of the active bitstream carrier. */
size_t evo_pt_grain_bytes(void);
int evo_pt_grain_frames(void);
int evo_pt_sample_rate(void);
const char *evo_pt_active_codec_name(void);

/* Restore HDMI PCM mode unconditionally (safe cleanup on exit or crash). */
void evo_pt_cleanup(void);

#ifdef __cplusplus
}
#endif

#endif /* EVO_PT_H */
