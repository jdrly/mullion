#define COM_NO_WINDOWS_H
#include "../../src/d3d12/d3d12_scene_scale.hpp"
#include <cstdio>
#include <mutex>
#include <unordered_map>

#define WARN(...) ((void)0)

namespace str {
template <class... T> std::string format(T &&...) { return {}; }
}
struct Logger {
  static void info(const std::string &) {}
};

namespace mullion {

using std::mutex;
template <class T> struct Rc : std::shared_ptr<T> {
  Rc(T *made = nullptr) : std::shared_ptr<T>(made) {}
};

struct Texture {};
struct SceneTarget {
  scene::Size size;
};

static int scalers = 0, retired = 0;
static bool scaler_fails = false;

struct SpatialScaler {
  bool ok = !scaler_fails;
  SpatialScaler(int, const WMTFXSpatialScalerInfo &, bool) { scalers++; }
  bool scaler() const { return ok; }
  bool fence() const { return ok; }
};

struct MTLD3D12Device {
  struct SceneScaling {
    double scale;
    mullion::mutex mutex;
    const void *swapchain = nullptr;
    scene::Size size;
    Rc<SpatialScaler> scaler;
    struct Candidate {
      bool depth;
      std::shared_ptr<SceneTarget> target;
    };
    std::unordered_map<Texture *, Candidate> candidates;
    void Resize(MTLD3D12Device *device, const void *owner, uint32_t width, uint32_t height);
    void
    Pair(MTLD3D12Device *, Texture *, Candidate &candidate) {
      if (scaler)
        candidate.target = std::make_shared<SceneTarget>(SceneTarget{size});
    }
  };
  int GetMTLDevice() { return 0; }
  bool UsesMetal4() { return true; }
};

template <class Release>
void
EndAfterWorkInFlight(MTLD3D12Device *, Release &&) {
  retired++;
}

void
#include "resize.inc"

}

using namespace mullion;

static int failures = 0;

static void
check(bool ok, const char *what) {
  if (!ok)
    failures++, std::printf("failed: %s\n", what);
}

int
main() {
  MTLD3D12Device device;
  MTLD3D12Device::SceneScaling scaling{.75};
  Texture texture;
  int first = 0, second = 0;
  scaling.candidates[&texture].depth = false;
  auto target = [&] { return scaling.candidates[&texture].target; };

  scaling.Resize(&device, &first, 1920, 1080);
  check(scalers == 1 && !retired && target() && target()->size.scaled_width == 1440, "the first size makes a scaler");
  auto kept = target();
  scaling.Resize(&device, &first, 1920, 1080);
  check(scalers == 1 && !retired && target() == kept, "the same size keeps the scaler and its targets");

  scaling.Resize(&device, &first, 2560, 1440);
  check(scalers == 2 && retired == 1 && target() != kept && target()->size.width == 2560, "another size makes new ones");
  scaling.Resize(&device, &first, 2560, 1600);
  check(scalers == 3 && retired == 2 && target()->size.height == 1600, "another height alone makes new ones");
  scaling.scale = .5;
  scaling.Resize(&device, &first, 2560, 1600);
  check(scalers == 4 && retired == 3 && target()->size.scaled_width == 1280, "another scale makes new ones");

  scaling.Resize(&device, &second, 2560, 1600);
  check(scalers == 4 && scaling.swapchain == &first, "a second swap chain takes nothing over");
  scaling.Resize(&device, &first, 0, 0);
  check(!scaling.swapchain && !scaling.scaler && !target() && retired == 4, "the owner's end releases them");
  scaling.Resize(&device, &second, 2560, 1600);
  check(scalers == 5 && scaling.swapchain == &second && target(), "another owner of the same size makes new ones");

  scaler_fails = true;
  scaling.Resize(&device, &second, 1920, 1080);
  check(scalers == 6 && !scaling.scaler && !target(), "a scaler Metal refuses leaves the scene native");
  scaler_fails = false;
  scaling.Resize(&device, &second, 1920, 1080);
  check(scalers == 7 && scaling.scaler && target(), "the same size tries again after a refusal");
  std::printf("scene resize %s\n", failures ? "failed" : "passed");
  return failures != 0;
}
