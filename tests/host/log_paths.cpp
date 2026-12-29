// contract: players share what Mullion logs, so no line of the bridge, a capture, a profile or a dump names the user:
// a path shows its last component at most. the statements are the sources' own (log_paths_parts.py), and what they log
// with is a fake
#include "unix/mullion_redact.h"
#include "util_string.hpp"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace mullion;

static std::vector<std::string> logged;

// an NSString's part in the statements
struct Text {
  std::string text;
  const char *UTF8String, *fileSystemRepresentation;
  Text(const std::string &from) :
      text(from), UTF8String(text.c_str()), fileSystemRepresentation(text.c_str()) {}
  Text(const char *from) : Text(std::string(from)) {}
  Text(const Text &from) : Text(from.text) {}
  Text stringByDeletingLastPathComponent() const { return text.substr(0, text.rfind('/')); }
};
struct Flight {
  struct {
    const void *ptr;
  } reason;
};
struct Capture {
  int frame_count;
};

static std::string Shown(const Text &text) { return text.text; }
static std::string Shown(const char *text) { return text; }
static std::string Shown(uint64_t number) { return std::to_string(number); }

// a format's arguments in its conversions' places, whatever those are
template <typename... Args>
static void
Print(const char *format, const Args &...args) {
  std::string line;
  size_t next = 0;
  const std::vector<std::string> shown = {Shown(args)...};
  for (; *format; format++) {
    if (*format != '%') {
      line += *format;
      continue;
    }
    format += strcspn(format, "@sdu");
    line += shown.at(next++);
  }
  logged.push_back(line);
}
template <typename... Args>
static void
PrintTo(FILE *, const char *format, const Args &...args) {
  Print(format, args...);
}
struct Logger {
  static void info(const std::string &line) { logged.push_back(line); }
};

#define NSLog Print
#define fprintf PrintTo
#define WARN(...) logged.push_back(str::format(__VA_ARGS__))
#define ERR WARN
#define DEBUG WARN
#include "log_paths_parts.hpp"
#undef fprintf

int
main() {
  const std::string home = "/Users/alice/Library/Application Support/";
  LockFile(home + "mullion/swtor.exe/shaders.v7.db-lock");
  EmptiedCache(home + "mullion/swtor.exe/com.apple.metal", 8192ull << 20, 2900ull << 20);
  MetalCache(home + "com.apple.metal");
  CaptureError("Metal did not start the capture (trace documents supported: 1): “" + home + "a.gputrace” exists");
  CaptureError("Metal did not start the capture (trace documents supported: 0): Capturing is not supported.");
  errno = ENOENT;
  TraceLog(home + "Logs");
  errno = ENOENT;
  TraceLog("/Users/alice");
  const Flight flight = {{"exit"}};
  FlightRecord(home + "swtor.exe.flight", &flight);
  CaptureTrigger("Z:\\Users\\alice\\trigger");
  CaptureFile(home + "swtor_F.7.gputrace", {2});
  DiagRecord("/home/alice/");
  DumpedShader("Z:\\Users\\alice\\dumps\\0123.dxbc");
  Frame(home + "swtor_swap_1.frame");

  const std::vector<std::string> want = {
      "[CacheWriter] Failed to open file for locking <redacted>/shaders.v7.db-lock",
      "[mullion] the Metal caches past 8192 MB: emptied <redacted>/swtor.exe (2900 MB)",
      "[mullion] Metal keeps its pipeline cache in <redacted>/com.apple.metal",
      "mullion: Metal did not start the capture (trace documents supported: 1): <redacted>\n",
      "mullion: Metal did not start the capture (trace documents supported: 0): Capturing is not supported.\n",
      "mullion: trace log in '<redacted>/Logs': No such file or directory\n",
      "mullion: trace log in '<redacted>': No such file or directory\n",
      "mullion: flight record of exit in <redacted>/swtor.exe.flight\n",
      "Mullion capture: a capture starts when <redacted>/trigger appears",
      "A new capture of 2 frame(s) will be saved to <redacted>/swtor_F.7.gputrace",
      "Mullion profile: a record could not be written in <redacted>, so the profile stops",
      "Dumped shader <redacted>/0123.dxbc",
      "D3D12 frame failed: <redacted>/swtor_swap_1.frame: readback allocation failed",
      "D3D12 frame failed: <redacted>/swtor_swap_1.frame: GPU work failed",
      "D3D12 frame failed: <redacted>/swtor_swap_1.frame: file could not be written",
      "D3D12 frame written: <redacted>/swtor_swap_1.frame",
  };
  int failures = logged.size() != want.size();
  for (size_t i = 0; i < logged.size() && i < want.size(); i++)
    if (logged[i] != want[i])
      failures++, printf("%s: %s\n", logged[i].find("alice") != std::string::npos ? "names the user" : "wrong line",
                         logged[i].c_str());
  printf("%zu log lines: %s\n", logged.size(), failures ? "failed" : "passed");
  return failures != 0;
}
