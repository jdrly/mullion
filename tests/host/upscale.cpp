// contract: MetalFX upscales a frame to the size it is shown at, and has nothing to do for one shown at its own size or
// smaller, whichever sizes came before (mullion_upscale.hpp)
#include "../../src/mullion/mullion_upscale.hpp"
#include <cstdio>

using mullion::UpscaleSize;
using mullion::UpscaleTo;

int
main() {
  const UpscaleSize input{1920, 1080}, none{};
  const struct {
    const char *what;
    UpscaleSize shown, upscaled;
  } windows[] = {
      {"twice the size", {3840, 2160}, {3840, 2160}},
      {"the same size", {1920, 1080}, none},
      {"back at twice", {3840, 2160}, {3840, 2160}},
      {"smaller", {1280, 720}, none},
      {"higher alone", {1920, 1200}, {1920, 1200}},
      {"wider alone", {2560, 1080}, {2560, 1080}},
      {"higher but narrower", {1728, 1117}, none},
      {"wider but lower", {2560, 1000}, none},
  };
  // the swap chain's: a scaler is made at each change to a size, and dropped at each to none
  UpscaleSize current;
  int made = 0, dropped = 0, failures = 0;
  for (auto &window : windows)
    for (int looks = 0; looks < 2; looks++) {
      auto size = UpscaleTo(input, window.shown);
      if (size != window.upscaled)
        failures++, std::printf("wrong: %s: %ux%u\n", window.what, size.width, size.height);
      if (size == current)
        continue;
      (size ? made : dropped)++;
      current = size;
    }
  if (made != 4 || dropped != 3)
    failures++, std::printf("wrong: %d scalers made and %d dropped\n", made, dropped);
  std::printf(failures ? "failed\n" : "passed\n");
  return failures != 0;
}
