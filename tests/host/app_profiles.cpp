// contract: SWTOR's client gets the Direct3D 12 options its profile names, whatever the case of its path, and what the
// user sets wins over them. no other program gets one: neither Guild Wars 2 nor a program whose name only contains
// the client's.
#include "config/config.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include <cstdio>

using namespace mullion;

std::string env::getEnvVar(const char *) { return ""; }
std::string env::getExePath() { return ""; }
std::string env::getExeName() { return ""; }
void Logger::info(const std::string &) {}
void Logger::warn(const std::string &) {}

static int failures = 0;

static void
expect(bool ok, const char *app, const char *option, const char *what) {
  if (!ok)
    failures++, printf("wrong: %s: %s %s\n", app, option, what);
}

int
main() {
  const struct {
    const char *name;
    bool value;
  } options[] = {
      {"d3d12.metal4", false}, {"d3d12.raytracing", false}, {"d3d12.reportUMA", false}, {"d3d12.fixedSamplers", true}
  };
  for (auto app : {R"(C:\Games\SWTOR\swtor\retailclient\swtor_RC2.exe)", R"(Z:\swtor\SWTOR_rc2.EXE)"})
    for (auto [option, value] : options) {
      expect(Config::getAppConfig(app).getOption<bool>(option, !value) == value, app, option,
             value ? "is not on" : "is not off");
      Config user;
      user.setOption(option, value ? "False" : "True");
      user.merge(Config::getAppConfig(app));
      expect(user.getOption<bool>(option, value) != value, app, option, "is not the user's");
    }
  for (auto app : {R"(C:\Guild Wars 2\Gw2-64.exe)", R"(C:\swtor\swtor.exe)", R"(C:\swtor\my_swtor_RC2.exe)",
                   R"(C:\swtor\swtor_RC2xexe)", R"(C:\swtor\swtor_RC2.exe.bak)", R"(C:\swtor_RC2.exe\launcher.exe)",
                   R"(C:\Games\helldivers2.exe)"})
    for (auto [option, value] : options) {
      auto config = Config::getAppConfig(app);
      // unset: each caller's own default comes back
      expect(config.getOption<bool>(option, true) && !config.getOption<bool>(option, false), app, option, "is set");
    }
  printf("app profiles: %s\n", failures ? "failed" : "passed");
  return failures != 0;
}
