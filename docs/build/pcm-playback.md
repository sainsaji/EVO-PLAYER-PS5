# PCM playback validation

The playback controller opens a neutral 48 kHz port. Stereo stays stereo.
Multichannel requests the eight-channel port, with stereo fallback on refusal.
The display descriptors cannot establish downstream ARC receiver support.
Automatic playback therefore uses decoded PCM. Object metadata and lossless
compressed transport through an AVR need independent hardware work. Legacy
settings remain serialized so an older build can still read them.

The queue accepts three complete 2048-frame blocks (128 ms) plus a producer
slot. A consumer releases the head after AudioOut accepts it. The clock
interpolates within that submission, bounded by the valid frame count.
This estimates media time and does not measure HDMI delay. A seek parks
both threads before resetting the ring. When the track ends, or has a hole
longer than the demuxer may read ahead, accepted silence moves the clock up to
the picture that is waiting. Otherwise the picture would stop with the sound. At EOF the decoder and resampler
drain into a zero-padded final slot. A rejected head is retained. The
decoder worker can reopen the same PCM format once per session.

## Host replay

Run the standard suite with `./tests/run_tests.sh`. The two additional
standalone tests need a Linux host with GCC, FFmpeg development packages
(libavformat, libavcodec, libavutil and libswresample) and FFmpeg CLI.
Use synthetic stereo input. The output path is overwritten.

```sh
p=projects/evoplayer
flags="-O1 -g -fsanitize=address,undefined -I$p/media/include -I$p/include"
gcc $flags tests/pcm_resample_host.c $p/media/src/evo_audio_resample.c \
  -lswresample -lavutil -lm -o /tmp/resample
/tmp/resample
gcc $flags -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -I$p/pp/include -I$p/ui/include -I$p/addons/include tests/pcm_pipeline_host.c \
  $p/media/src/evo_audio_resample.c -lswresample -lavcodec -lavformat -lavutil \
  -lm -pthread -o /tmp/pipeline
ffmpeg -v error -f lavfi -i sine=frequency=997:sample_rate=48000:duration=1.537 \
  -ac 2 -c:a flac /tmp/input.flac
timeout 20 /tmp/pipeline /tmp/input.flac /tmp/port.raw
ffmpeg -v error -i /tmp/input.flac -ar 48000 -ac 2 -f s16le /tmp/ref.raw
cmp /tmp/port.raw /tmp/ref.raw
```

The mock rejects three submissions and checks the retry, reopen count,
tail padding and media count. The test drives FFmpeg directly, leaving
console demux, controller, native decoder and physical output untested.

For a development-only silence check, pass `--diag-zero-pcm` to
`scripts/package-app.sh`. This replaces the first 480000 accepted
PCM frames with zeros while retaining the same open port and timeline.
Compare with the ordinary build on the same input and route. Do not use
the diagnostic package for distribution.
