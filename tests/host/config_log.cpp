// contract: players share their logs, so a path in one shows its last component at most, and never the user's name:
// neither from the helpers (util_string.hpp, and unix/mullion_redact.h, which gives the same) nor in any line the
// configuration writes, whether the path is a value or the configuration file's own. the program still gets the value
// whole, and a number only where the text is one that fits.
#include "config/config.hpp"
#include "log/log.hpp"
#include "unix/mullion_redact.h"
#include "util_env.hpp"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <unistd.h>

using namespace mullion;

static std::map<std::string, std::string> environment;
static std::string logged;

std::string env::getEnvVar(const char *name) { return environment[name]; }
std::string env::getExePath() { return ""; }
std::string env::getExeName() { return ""; }
void Logger::info(const std::string &line) { logged += line + "\n"; }
void Logger::warn(const std::string &line) { logged += line + "\n"; }

static int failures = 0;

static void
expect(const std::string &got, const std::string &want) {
  if (got != want)
    failures++, printf("got \"%s\", want \"%s\"\n", got.c_str(), want.c_str());
}

static void
logs(const std::string &line) {
  if (("\n" + logged).find("\n" + line + "\n") == std::string::npos)
    failures++, printf("not logged: %s\n", line.c_str());
}

static void
logs_no_folder() {
  for (auto part : {"alice", "Users", "Support", "Z:", "\\"})
    if (logged.find(part) != std::string::npos)
      failures++, printf("%s is in the log:\n%s", part, logged.c_str());
}

static void
paths() {
  const std::pair<const char *, const char *> cases[] = {
      {"/Users/alice/Library/Application Support/Game/mullion.conf", "<redacted>/mullion.conf"},
      {R"(Z:\Users\alice\Application Support\seed.bin)", "<redacted>/seed.bin"},
      {"Z:/Users/alice/Application Support/mullion/seed.bin", "<redacted>/seed.bin"},
      {R"(Z:/Users\alice/Application Support\seed.bin)", "<redacted>/seed.bin"},
      {R"(\\?\unix\Users\alice\seed.bin)", "<redacted>/seed.bin"},
      {R"("/Users/alice/my seed.bin")", "<redacted>/my seed.bin"},
      {R"(Z:\Users\"alice b"\seed.bin)", "<redacted>/seed.bin"},
      {"/Users/alice/Caches/", "<redacted>/Caches"},
      {R"(Z:\Users\alice\Caches\\)", "<redacted>/Caches"},
      {"folder/", "<redacted>/folder"},
      {"Z:seed.bin", "<redacted>/seed.bin"},
      // the last component is the user, also where an unquoted value ended at the space in it
      {"/Users/alice", "<redacted>"},
      {"/Users//alice//", "<redacted>"},
      {R"(C:\users\alice)", "<redacted>"},
      {"/home/alice/", "<redacted>"},
      {"Z:Users/alice", "<redacted>"},
      {R"(C:Users\alice\)", "<redacted>"},
      {R"( "Z:Users/alice" )", "<redacted>"},
      // the same with other text in front, as a quote that is never closed leaves it
      {"foo=Z:Users/alice", "<redacted>"},
      {R"(foo=Z:\Users\alice)", "<redacted>"},
      {R"(foo="bar Z:Users/alice)", "<redacted>"},
      {R"("a;d3d12.pipelineList = Z:Users\alice\)", "<redacted>"},
      {R"(Z:\seed.bin;d3d12.pipelineList=C:home/alice)", "<redacted>"},
      {"a;d3d12.pipelineList=Users/alice", "<redacted>"},
      {"a;d3d12.pipelineList = home/alice", "<redacted>"},
      {"foo=Z:Users/alice/seed.bin", "<redacted>/seed.bin"},
      {"foo=Z:Superusers/seed.bin", "<redacted>/seed.bin"},
      {" /Users/alice/Caches/ ", "<redacted>/Caches"},
      {" Z:seed.bin", "<redacted>/seed.bin"},
      {"/", "<redacted>"},
      {R"(Z:\)", "<redacted>"},
      {"Z:", "<redacted>"},
      {"mullion.conf", "mullion.conf"},
      {R"("my seed.bin")", "my seed.bin"},
      {"MULLION_CONFIG", "MULLION_CONFIG"},
      {"Users: a = home; b", "Users: a = home; b"},
      {"True", "True"},
      {"-1.5", "-1.5"},
      {"", ""},
      {" ", ""},
  };
  for (auto [path, want] : cases) {
    expect(str::redactPath(path), want);
    expect(WMTRedactPath(path).text, want);
  }
  expect(WMTRedactPath(nullptr).text, "");
  // the bridge's has room for so much and shows nothing of what is longer
  auto longest = "/Users/alice/" + std::string(kRedactedPathMax - 1 - strlen("/Users/alice/"), 'a');
  expect(WMTRedactPath(longest.c_str()).text, str::redactPath(longest));
  expect(WMTRedactPath((longest + "a").c_str()).text, "<redacted>");
}

static void
texts() {
  const std::pair<const char *, const char *> cases[] = {
      {R"(Error Domain=Archive Code=3 "no space at file:///Users/alice/A B/c.metallib" UserInfo={x})",
       R"(Error Domain=Archive Code=3 "no space at <redacted>)"},
      {R"(open 'Z:\Users\alice\c' failed)", "open '<redacted>"},
      {"/Users/alice/c is missing", "<redacted>"},
      {"Metal faulted", "Metal faulted"},
      {"", ""},
  };
  for (auto [text, want] : cases) {
    expect(str::redactText(text), want);
    expect(WMTRedactText(text).text, want);
  }
}

template <typename T>
static void
number(const std::string &text, T want) {
  Config config;
  config.setOption("number", text);
  // what getOption keeps where the text is no number
  auto got = config.getOption<T>("number", T(7));
  if (got != want)
    failures++, printf("\"%s\" is %.9g, want %.9g\n", text.c_str(), double(got), double(want));
}

static void
numbers() {
  const std::pair<const char *, int32_t> integers[] = {
      {"0", 0},
      {"-0", 0},
      {"0060", 60},
      {"-60", -60},
      {"2147483647", INT32_MAX},
      {"-2147483648", INT32_MIN},
      {"2147483648", 7},
      {"-2147483649", 7},
      {"4294967297", 7},
      {"99999999999999999999", 7},
      {"", 7},
      {"-", 7},
      {"--1", 7},
      {"+1", 7},
      {" 1", 7},
      {"1x", 7},
      {"0x10", 7},
  };
  for (auto [text, want] : integers)
    number(text, want);

  const std::pair<std::string, float> floats[] = {
      {"2", 2.0f},
      {"-1.5", -1.5f},
      {"0.1", 0.1f},
      {"1.3333", 1.3333f},
      {"16777217.5", 16777217.5f},
      {"20000000000000000000", 2e19f},
      {"0.5" + std::string(400, '0'), 0.5f},
      {"0." + std::string(400, '3'), 1.0f / 3},
      {"1" + std::string(39, '0'), 7.0f},
      {"-1" + std::string(400, '0'), 7.0f},
      {"", 7.0f},
      {"-", 7.0f},
      {".5", 7.0f},
      {"1.", 7.0f},
      {"1.5x", 7.0f},
      {"1e3", 7.0f},
      {"nan", 7.0f},
  };
  for (auto &[text, want] : floats)
    number(text, want);
}

int
main() {
  paths();
  texts();
  numbers();

  auto root = std::filesystem::temp_directory_path() / ("mullion-config-log-" + std::to_string(getpid()));
  auto folder = root / "Users/alice/Application Support";
  std::filesystem::create_directories(folder);
  auto file = folder / "game.conf";
  std::ofstream(file) << "d3d12.pipelineList = \"Z:/Users/alice/Application Support/first.bin\"\n"
                         "d3d12.pipelineList = \"Z:/Users/alice/Application Support/seed.bin\"\n"
                         "d3d12.metal4\n"
                         "d3d12.raytracing = False\n";
  environment["MULLION_CONFIG_FILE"] = file.string();
  auto config = Config::getUserConfig();
  config.logOptions();
  logs("Found config file: <redacted>/game.conf");
  logs("Config: 'd3d12.pipelineList' is set twice, to '<redacted>/first.bin' by <redacted>/game.conf and to "
       "'<redacted>/seed.bin' by <redacted>/game.conf");
  logs("Config: 'd3d12.metal4' in <redacted>/game.conf has no '=': the line sets nothing");
  logs("  d3d12.pipelineList = <redacted>/seed.bin (from <redacted>/game.conf)");
  logs("  d3d12.raytracing = False (from <redacted>/game.conf)");
  logs_no_folder();
  expect(config.getOption<std::string>("d3d12.pipelineList"), "Z:/Users/alice/Application Support/seed.bin");

  logged.clear();
  environment["MULLION_CONFIG_FILE"] = (folder / "none.conf").string();
  environment["MULLION_CONFIG"] =
      R"(d3d12.pipelineList="Z:\Users\alice\Application Support\env.bin";d3d12.metal4=True;/Users/alice/typo)";
  auto given = Config::getUserConfig();
  given.logOptions();
  logs("Found config env: d3d12.pipelineList=<redacted>/env.bin;d3d12.metal4=True;<redacted>/typo");
  logs("  d3d12.pipelineList = <redacted>/env.bin (from MULLION_CONFIG)");
  logs("  d3d12.metal4 = True (from MULLION_CONFIG)");
  expect(given.getOption<std::string>("d3d12.pipelineList"), R"(Z:\Users\alice\Application Support\env.bin)");

  logged.clear();
  environment["MULLION_CONFIG"] = R"( d3d12.pipelineList = "Z:Users/alice" ; d3d12.metal4 = True )";
  Config::getUserConfig().logOptions();
  logs("Found config env: d3d12.pipelineList=<redacted>;d3d12.metal4=True");
  logs("  d3d12.pipelineList = <redacted> (from MULLION_CONFIG)");
  logs_no_folder();

  logged.clear();
  given.merge(config);
  logs("Config: 'd3d12.pipelineList' is set twice, to '<redacted>/env.bin' by MULLION_CONFIG and to "
       "'<redacted>/seed.bin' by a later one");
  logs_no_folder();

  // the value kept is the first one's, and so is the source
  logged.clear();
  given.logOptions();
  logs("  d3d12.pipelineList = <redacted>/env.bin (from MULLION_CONFIG)");
  logs("  d3d12.raytracing = False (from <redacted>/game.conf)");

  logged.clear();
  environment["MULLION_CONFIG"] =
      R"(;;d3d12.pipelineList="Z:\Users\alice;b\one;two.bin";d3d12.metal4=True;d3d12.raytracing="a;";)";
  auto quoted = Config::getUserConfig();
  quoted.logOptions();
  logs("Found config env: d3d12.pipelineList=<redacted>/one;two.bin;d3d12.metal4=True;d3d12.raytracing=a;");
  logs("  d3d12.pipelineList = <redacted>/one;two.bin (from MULLION_CONFIG)");
  logs("  d3d12.metal4 = True (from MULLION_CONFIG)");
  logs("  d3d12.raytracing = a; (from MULLION_CONFIG)");
  logs_no_folder();
  expect(quoted.getOption<std::string>("d3d12.pipelineList"), R"(Z:\Users\alice;b\one;two.bin)");

  logged.clear();
  environment["MULLION_CONFIG"] = R"(d3d12.raytracing="a;d3d12.pipelineList=Z:Users/alice)";
  Config::getUserConfig().logOptions();
  logs("Found config env: d3d12.raytracing=<redacted>");
  logs("  d3d12.raytracing = <redacted> (from MULLION_CONFIG)");
  logs_no_folder();

  std::filesystem::remove_all(root);
  printf("config log: %s\n", failures ? "failed" : "passed");
  return failures != 0;
}
