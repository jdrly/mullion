// Direct3D 12 CheckFeatureSupport, feature level 12_2 requires DXR tier 1.1.
// https://learn.microsoft.com/windows/win32/direct3d12/hardware-feature-levels#hardware-support-for-direct3d-12-features
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <d3d12.h>
#include "../../src/util/config/config.hpp"
#include "../../src/util/log/log.hpp"
#include "../../src/util/util_env.hpp"
#include "../../src/util/util_switch.hpp"

using namespace mullion;

constexpr auto D3D_FEATURE_LEVEL_12_2 = D3D_FEATURE_LEVEL(0xc200);
constexpr auto D3D_SHADER_MODEL_6_5 = D3D_SHADER_MODEL(0x65);
constexpr auto D3D12_RAYTRACING_TIER_1_1 = D3D12_RAYTRACING_TIER(11);
constexpr int D3D12_VARIABLE_SHADING_RATE_TIER_2 = 2, D3D12_MESH_SHADER_TIER_1 = 10;
constexpr int D3D12_SAMPLER_FEEDBACK_TIER_0_9 = 90, D3D12_SAMPLER_FEEDBACK_TIER_1_0 = 100;
struct D3D12_FEATURE_DATA_D3D12_OPTIONS6 {
  int VariableShadingRateTier = D3D12_VARIABLE_SHADING_RATE_TIER_2;
};
struct D3D12_FEATURE_DATA_D3D12_OPTIONS7 {
  int MeshShaderTier = D3D12_MESH_SHADER_TIER_1;
  int SamplerFeedbackTier = D3D12_SAMPLER_FEEDBACK_TIER_1_0;
};

static std::string app;
std::string env::getExePath() { return app; }
std::string env::getExeName() { return app.substr(app.find_last_of("/\\") + 1); }
std::string env::getEnvVar(const char *name) {
  const char *value = std::getenv(name);
  return value ? value : "";
}
void Logger::info(const std::string &message) { std::puts(message.c_str()); }
void Logger::warn(const std::string &message) { std::puts(message.c_str()); }

static HRESULT
CheckFeatureSupport(D3D12_FEATURE feature, void *pFeatureData, UINT DataSize) {
  constexpr bool report_emulated_features = true;
  switch (feature) {
#include "profile_queries.inc"
  case D3D12_FEATURE_D3D12_OPTIONS: {
    auto &options = *static_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS *>(pFeatureData);
    options = {};
    options.OutputMergerLogicOp = options.ROVsSupported = options.TypedUAVLoadAdditionalFormats = TRUE;
    options.ResourceBindingTier = D3D12_RESOURCE_BINDING_TIER_3;
    options.TiledResourcesTier = D3D12_TILED_RESOURCES_TIER_3;
    options.ConservativeRasterizationTier = D3D12_CONSERVATIVE_RASTERIZATION_TIER_3;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS2:
    static_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS2 *>(pFeatureData)->DepthBoundsTestSupported = TRUE;
    return S_OK;
  default:
    return S_OK;
  }
}

static bool immediate_markers;

static void
ReadOptions() {
#include "profile_options.inc"
}

int
main(int argc, char **argv) {
  if (argc != 6)
    return 2;
  app = argv[1];
  bool rays = std::string(argv[2]) == "on";
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
  D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1};
  D3D12_FEATURE_DATA_FEATURE_LEVELS levels{2, requested, {}};
  if (CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options)) != S_OK ||
      CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels)) != S_OK ||
      options.RaytracingTier != (rays ? D3D12_RAYTRACING_TIER_1_1 : D3D12_RAYTRACING_TIER_NOT_SUPPORTED) ||
      levels.MaxSupportedFeatureLevel != (rays ? D3D_FEATURE_LEVEL_12_2 : D3D_FEATURE_LEVEL_12_1)) {
    std::printf("failed: %s expected DXR %s, got tier %u, level %#x\n", argv[1], argv[2], options.RaytracingTier,
                levels.MaxSupportedFeatureLevel);
    return 1;
  }
  bool expected_async = std::string(argv[3]) == "on";
  bool expected_queue = std::string(argv[4]) == "on";
  bool got_async = Config::getInstance().getSwitch(
      "d3d12.asyncArchive", env::getEnvVar("MULLION_D3D12_ASYNC_ARCHIVE"), false, sw::exactlyOne);
  bool got_queue = Config::getInstance().getSwitch(
      "d3d12.queueResidency", env::getEnvVar("MULLION_D3D12_QUEUE_RESIDENCY"), false, sw::exactlyOne);
  if (got_async != expected_async || got_queue != expected_queue) {
    std::printf("failed: %s expected asyncArchive=%s queueResidency=%s, got %d %d\n",
                argv[1], argv[3], argv[4], int(got_async), int(got_queue));
    return 1;
  }
  ReadOptions();
  if (immediate_markers != (std::string(argv[5]) == "on")) {
    std::printf("failed: %s expected immediateMarkers=%s, got %d\n", argv[1], argv[5], int(immediate_markers));
    return 1;
  }
  return 0;
}
