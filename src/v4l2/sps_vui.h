// H.264 SPS rewriting: add/replace the VUI video_signal_type + colour_description fields.
// The Pi hardware encoder emits an SPS without colour information; clients (e.g. Moonlight) then assume
// Rec.601 and shift colours of a Rec.709 stream. This patches the SPS inside an Annex-B buffer.
#pragma once

#include <cstdint>
#include <vector>

namespace v4l2enc {

  /// Rewrites every SPS NAL unit in the Annex-B buffer so its VUI carries the given colour description.
  /// Only touches SPS units that already have a VUI (the Pi encoder always writes one). Idempotent.
  /// @return true when at least one SPS was rewritten.
  bool set_sps_colour(std::vector<uint8_t> &annexb, bool full_range, uint8_t primaries, uint8_t transfer, uint8_t matrix);

}  // namespace v4l2enc
