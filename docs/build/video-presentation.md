# Presentation and surface lifetime

The decode thread chooses one of three descriptors. It skips both the
latest publication and the last acquisition by the single render thread.
The mutex protects that choice and the final publication. Pacing and
copies happen outside it. A pause, seek or close invalidates work in
progress. File close follows decoder shutdown and precedes pool teardown.

A native NV12 or P010 frame can avoid pixel staging when it belongs to
a known decoder slot, has matching padded height and satisfies the AGC
alignment requirements. Reorder entries reserve their slots. So does a
target the decoder accepted and has not returned. Console logs on FW 13.60
show none: calls without a picture report `acc=0`. Publishing
holds another reference. A GPU submission holds its own reference until
the corresponding end-of-pipe marker retires. No completion is inferred
from time spent waiting. A pending flip blocks reuse of its buffer.

Other frames use grow-only CPU storage per descriptor. Three 3840 by
2160 10-bit frames can occupy about 71.2 MiB plus metadata and alignment.
AGC may need a second upload. Unsupported software formats use one
swscale scratch image. Frame serials identify cached output independently
of timestamps. A repeated PTS can carry new pixels or Dolby Vision data.

Run `./tests/run_tests.sh` for ownership, seek, stride, clock and cache
checks. For console validation use the documented hardware cycle. Inspect
`staged_bytes`, frame drops, GPU fence and flip results on H.264 and HEVC,
including seek, pause, subtitle redraw and same-PTS episode changes.
The staged byte counter covers presentation copies only. A host test
cannot certify direct memory visibility or HDR negotiation.
