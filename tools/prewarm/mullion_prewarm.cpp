// mullion-prewarm.exe: builds the pipelines of a game before it starts, through Mullion's own Direct3D 11 device
// (IMullionPrewarm, src/d3d11/d3d11_prewarm.hpp)
//
//   mullion-prewarm.exe [--seed <path> --seed-sha256 <64 hex digits>] [--timeout <seconds>]  < <shaders>
//
// stdin is gw2-shader-extract's stream (ReadShaders). stdout is lines, each flushed and ending with \n alone:
//
//   @cache metal=<path> shader=<path> recipe=<path> airconv=<version>
//       once, before the first shader is read. the paths are macOS's in UTF-8, unquoted, and empty where there is none
//   @progress <done> <total>
//       the pipelines, once they are queued and whenever more are done. one that failed counts as done
//
// a console's Ctrl+C, Ctrl+Break and close, and the timeout, finish and store what is being built and leave the rest.
// exit status: 0 done, also when single pipelines failed (stderr says how many), 1 an error, 2 bad arguments,
// 3 cancelled or timed out
//
// what it builds helps a game only with the game's caches: the game's loader and bundle, its MULLION_SHADER_CACHE_PATH,
// and MULLION_USE_DEFAULT_METAL_CACHE=1 for both (docs/gw2/README.md)
#include "mullion_prewarm.hpp"
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <io.h>

using namespace mullion::prewarm;

static std::atomic<bool> stop = false;

static BOOL WINAPI
OnConsoleEvent(DWORD event) {
  if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT && event != CTRL_CLOSE_EVENT)
    return FALSE;
  stop = true;
  // the process ends when this returns, and main has still to store what was built
  if (event == CTRL_CLOSE_EVENT)
    Sleep(INFINITE);
  return TRUE;
}

static int64_t
ReadInput(void *to, size_t size) {
  DWORD got = 0;
  if (ReadFile(GetStdHandle(STD_INPUT_HANDLE), to, DWORD(size), &got, nullptr))
    return got;
  DWORD error = GetLastError();
  return error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF ? 0 : -1;
}

static bool
ReadSeedFile(const std::wstring &name, std::string &seed) {
  constexpr uintmax_t kMaxSeed = 64 << 20; // PipelineReplay::LoadSeed's
  std::filesystem::path path(name);
  std::error_code error;
  auto size = std::filesystem::file_size(path, error);
  if (error || !size || size > kMaxSeed)
    return false;
  seed.resize(size_t(size));
  return bool(std::ifstream(path, std::ios::binary).read(seed.data(), std::streamsize(size)));
}

extern "C" int
wmain(int argc, wchar_t **argv) {
  auto start = Clock::now();
  auto options = ParseOptions({argv + 1, argv + argc});
  if (!options) {
    std::fputs("usage: mullion-prewarm.exe [--seed <path> --seed-sha256 <64 hex digits>] [--timeout <seconds>]\n",
               stderr);
    return kUsage;
  }
  SetConsoleCtrlHandler(OnConsoleEvent, TRUE);
  _setmode(_fileno(stdout), _O_BINARY);

  std::string seed;
  if (!options->seed.empty() && !ReadSeedFile(options->seed, seed)) {
    std::fputs("mullion-prewarm: the seed can't be read, is empty or is over 64 MiB\n", stderr);
    return kError;
  }
  ID3D11Device *device = nullptr;
  HRESULT hr = D3D11CreateDevice(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr
  );
  IMullionPrewarm *prewarm = nullptr;
  if (SUCCEEDED(hr))
    hr = device->QueryInterface(__uuidof(IMullionPrewarm), reinterpret_cast<void **>(&prewarm));
  if (FAILED(hr)) {
    std::fprintf(stderr, "mullion-prewarm: no Direct3D 11 device of Mullion's: 0x%08x\n", unsigned(hr));
    return kError;
  }
  std::optional<Clock::time_point> deadline;
  if (options->timeout)
    deadline = start + *options->timeout;
  auto result = Run(*prewarm, seed, options->seed_sha256, ReadInput, stop, deadline, stdout, stderr);
  // the reading thread may still use the device, so nothing is torn down under it
  if (result.reading)
    TerminateProcess(GetCurrentProcess(), UINT(result.exit));
  prewarm->Release();
  device->Release();
  return result.exit;
}
