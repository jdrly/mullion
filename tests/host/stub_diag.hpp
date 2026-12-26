// diagnostics, the log and the environment for a test that sets none of them: include it after mullion_diag.hpp
#pragma once

void
WMTDiagTimeCalls() {}
void
mullion::Logger::err(const std::string &) {}
void
mullion::Logger::warn(const std::string &) {}
std::string
mullion::env::getEnvVar(const char *) {
  return {};
}
const mullion::trace::Mask &
mullion::trace::Get() {
  static const Mask none;
  return none;
}
std::string
mullion::trace::Directory() {
  return {};
}
