#include "util_string.hpp"
#include <algorithm>
#include <cassert>
#include <map>

using DWORD = uint32_t;
constexpr DWORD MAX_PATH = 260;
static std::map<std::wstring, std::wstring> vars;
static std::wstring exe;
static const std::wstring longValue(3 * MAX_PATH, L'x');

static DWORD
GetEnvironmentVariableW(const WCHAR *name, WCHAR *buffer, DWORD size) {
  auto it = vars.find(name);
  if (it == vars.end())
    return 0;
  auto &value = it->second;
  DWORD required = value.size() + 1;
  if (!buffer && it->first == L"GROW")
    value = longValue;
  if (size < required)
    return required;
  std::copy_n(value.c_str(), required, buffer);
  return required - 1;
}

static DWORD
GetModuleFileNameW(void *, WCHAR *buffer, DWORD size) {
  if (exe.empty())
    return 0;
  DWORD count = std::min<DWORD>(size - 1, exe.size());
  std::copy_n(exe.data(), count, buffer);
  buffer[count] = 0;
  return exe.size() >= size ? size : count;
}

namespace mullion::env {
#define _WIN32
#include "env.inc"
#undef _WIN32
}

int
main() {
  using namespace mullion::env;
  const std::string expected(longValue.size(), 'x');
  vars[L"LONG"] = longValue;
  assert(getEnvVar("LONG") == expected);
  vars[L"GROW"] = L"x";
  assert(getEnvVar("GROW") == expected);
  vars[L"EMPTY"] = L"";
  assert(getEnvVar("EMPTY").empty());
  assert(getEnvVar("MISSING").empty());

  vars[L"DXMT_TEST"] = L"legacy";
  assert(getEnvVar("MULLION_TEST") == "legacy");
  vars[L"MULLION_TEST"] = L"";
  assert(getEnvVar("MULLION_TEST") == "legacy");
  vars[L"MULLION_TEST"] = L"current";
  assert(getEnvVar("MULLION_TEST") == "current");

  assert(getExePath().empty());
  exe = L"C:\\" + longValue + L"\\test.exe";
  assert(getExePath() == "C:\\" + expected + "\\test.exe");
}
