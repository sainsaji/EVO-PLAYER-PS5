-- Sound Presets: the `audio` kind's built-in example (#402). A preset only
-- names values; EVO's DSP does the work on decoded audio (never on bitstream
-- passthrough). The rows show in the player menu (hold Options in the player).
--
--   night     0..100   compresses loud passages (explosions) towards speech
--   dialogue  0..12 dB lifts voices (the centre channel; the speech band on stereo)
--   bass / mid / treble  -12..12 dB  (shelf at 120 Hz, bell at 1 kHz, shelf at 8 kHz)

function presets(media)
  return {
    { id = "night",   label = "Night mode",    detail = "Quiet loud scenes, keep voices clear", night = 70, dialogue = 4 },
    { id = "voices",  label = "Clear voices",  detail = "Lift dialogue over music and effects", dialogue = 8, bass = -2 },
    { id = "late",    label = "Late night",    detail = "Strongest compression for low volume", night = 100, dialogue = 6, bass = -6 },
    { id = "bass",    label = "Bass boost",    detail = "More low end", bass = 6 },
    { id = "bright",  label = "Brighter",      detail = "More detail on dull mixes", treble = 4, mid = 1 },
  }
end
