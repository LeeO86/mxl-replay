#pragma once

#include "media/frame.hpp"

namespace replay
{
// The picture of an output whose channel makes a finished clip: "Exporting…" in grey on near-black.
Frame10 exportCard(int width, int height);
} // namespace replay
