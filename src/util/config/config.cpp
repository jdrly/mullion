/*
 * This file is part of DXMT, Copyright (c) 2023 Feifan He
 *
 * Derived from a part of DXVK (originally under zlib License),
 * Copyright (c) 2017 Philip Rebohle
 * Copyright (c) 2019 Joshua Ashton
 *
 * See <https://github.com/doitsujin/dxvk/blob/master/LICENSE>
 */

#include <array>
#include <charconv>
#include <fstream>
#include <sstream>
#include <iostream>
#include <regex>
#include <utility>
#include <vector>
#include <cmath>

#include "config.hpp"

#include "../log/log.hpp"

#include "../util_env.hpp"

namespace mullion {

  class SingletonConfig : public Config {
  public:
    SingletonConfig() {
      merge(Config::getUserConfig());
      merge(Config::getAppConfig(env::getExePath()));
      // what this process will actually do, once, from the one place that knows every source: until now the
      // effective list was built and never printed, so a run could not say which option decided a result
      logOptions();
    };

    SingletonConfig(SingletonConfig const&) = delete;             
    SingletonConfig(SingletonConfig&&) = delete;                 
    SingletonConfig& operator=(SingletonConfig const&) = delete; 
    SingletonConfig& operator=(SingletonConfig &&) = delete;  
  };

  using ProfileList = std::vector<std::pair<const char*, Config>>;


  const static ProfileList g_profiles = {{
    { R"(\\SONIC_X_SHADOW_GENERATIONS\.exe$)", {{
      { "d3d11.ignoreMapFlagNoWait",   "True" },
    }} },
    { R"(\\OMORI\.exe$)", {{
      { "dxgi.forceSDR",   "True" },
    }} },
    /** Shadow of the Tomb Raider */
    { R"(\\SotTR\.exe$)", {{
      { "d3d11.defuseFma",   "True" },
    }} },
    /** Helldivers 2 */
    { R"(\\helldivers2\.exe$)", {{
      { "d3d11.maxFeatureLevel",   "12_1" },
    }} },
    /** Star Wars: The Old Republic */
    { R"(\\swtor_RC2\.exe$)", {{
      { "d3d12.metal4",       "False" },
      { "d3d12.raytracing",   "False" },
      { "d3d12.reportUMA",    "False" },
      { "d3d12.fixedSamplers", "True" },
    }} },
  }};

  const Config* findProfile(const ProfileList& profiles, const std::string& appName) {
    auto appConfig = std::find_if(profiles.begin(), profiles.end(),
      [&appName] (const std::pair<const char*, Config>& pair) {
        std::regex expr(pair.first, std::regex::extended | std::regex::icase);
        return std::regex_search(appName, expr);
      });

    return appConfig != profiles.end()
      ? &appConfig->second
      : nullptr;
  }


  static bool isWhitespace(char ch) {
    return ch == ' ' || ch == '\x9' || ch == '\r';
  }


  static bool isValidKeyChar(char ch) {
    return (ch >= '0' && ch <= '9')
        || (ch >= 'A' && ch <= 'Z')
        || (ch >= 'a' && ch <= 'z')
        || (ch == '.' || ch == '_');
  }


  static size_t skipWhitespace(const std::string& line, size_t n) {
    while (n < line.size() && isWhitespace(line[n]))
      n += 1;
    return n;
  }


  /// The parts of \c line between semicolons, but for those inside quotes, without the empty ones
  static std::vector<std::string> splitOptions(const std::string& line) {
    std::vector<std::string> options(1);
    bool insideString = false;

    for (char ch : line) {
      if (ch == '"')
        insideString = !insideString;

      if (ch == ';' && !insideString)
        options.emplace_back();
      else
        options.back() += ch;
    }

    std::erase(options, "");
    return options;
  }


  struct ConfigContext {
    bool active;
  };


  static void parseUserConfigLine(Config& config, ConfigContext& ctx, const std::string& line, const std::string& source) {
    std::stringstream key;
    std::stringstream value;

    // Extract the key
    size_t n = skipWhitespace(line, 0);

    if (n < line.size() && line[n] == '[') {
      n += 1;

      size_t e = line.size() - 1;
      while (e > n && line[e] != ']')
        e -= 1;

      while (n < e)
        key << line[n++];

      ctx.active = key.str() == env::getExeName();
    } else {
      while (n < line.size() && isValidKeyChar(line[n]))
        key << line[n++];

      // Check whether the next char is a '='
      n = skipWhitespace(line, n);
      if (n >= line.size() || line[n] != '=') {
        // a key with no value is a typo that silently does nothing today. an empty key is a comment or a blank line,
        // which is not the reader's mistake to report
        if (!key.str().empty())
          WARN("Config: '", key.str(), "' in ", source, " has no '=': the line sets nothing");
        return;
      }

      // Extract the value
      bool insideString = false;
      n = skipWhitespace(line, n + 1);

      while (n < line.size()) {
        if (!insideString && isWhitespace(line[n]))
          break;

        if (line[n] == '"') {
          insideString = !insideString;
          n++;
        } else
          value << line[n++];
      }

      if (ctx.active)
        config.setOption(key.str(), value.str(), source);
    }
  }


  Config::Config() { }
  Config::~Config() { }


  Config::Config(OptionMap&& options)
  : m_options(std::move(options)) { }


  void Config::merge(const Config& other) {
    for (auto& pair : other.m_options) {
      auto existing = m_options.find(pair.first);
      if (existing != m_options.end() && existing->second != pair.second) {
        auto where = m_sources.find(pair.first);
        WARN("Config: '", pair.first, "' is set twice, to '", str::redactPath(existing->second), "' by ",
             where != m_sources.end() && !where->second.empty() ? where->second : "an earlier source",
             " and to '", str::redactPath(pair.second), "' by a later one");
      }
      if (!m_options.insert(pair).second)
        continue;
      auto source = other.m_sources.find(pair.first);
      if (source != other.m_sources.end())
        m_sources.insert_or_assign(pair.first, source->second);
    }
  }


  void Config::setOption(const std::string& key, const std::string& value, const std::string& source) {
    auto previous = m_options.find(key);
    if (previous != m_options.end() && previous->second != value) {
      // last one wins, and the effective list will show only that one: say what was replaced and by what
      auto where = m_sources.find(key);
      WARN("Config: '", key, "' is set twice, to '", str::redactPath(previous->second), "' by ",
           where != m_sources.end() && !where->second.empty() ? where->second : "an earlier source",
           " and to '", str::redactPath(value), "' by ", source.empty() ? "the built-in profile" : source);
    }
    m_options.insert_or_assign(key, value);
    if (!source.empty())
      m_sources.insert_or_assign(key, source);
  }


  std::string Config::getOptionValue(const char* option) const {
    auto iter = m_options.find(option);

    return iter != m_options.end()
      ? iter->second : std::string();
  }


  bool Config::parseOptionValue(
    const std::string&  value,
          std::string&  result) {
    result = value;
    return true;
  }


  bool Config::parseOptionValue(
    const std::string&  value,
          bool&         result) {
    static const std::array<std::pair<const char*, bool>, 2> s_lookup = {{
      { "true",  true  },
      { "false", false },
    }};

    return parseStringOption(value,
      s_lookup.begin(), s_lookup.end(), result);
  }


  bool Config::parseOptionValue(
    const std::string&  value,
          int32_t&      result) {
    int32_t intval = 0;
    const char* end = value.data() + value.size();

    // Takes a '-', but no '+'
    auto [last, error] = std::from_chars(value.data(), end, intval);
    if (error != std::errc() || last != end)
      return false;

    result = intval;
    return true;
  }


  bool Config::parseOptionValue(
    const std::string&  value,
          float&        result) {
    if (value.size() == 0)
      return false;

    // Parse sign
    size_t pos = 0;
    bool negate = false;

    if (value[0] == '-') {
      negate = true;

      if (++pos == value.size())
        return false;
    }

    // Parse integer part
    double number = 0.0;

    if (value[pos] == '.')
      return false;

    while (pos < value.size()) {
      if (value[pos] == '.') {
        if (++pos == value.size())
          return false;
        break;
      }

      if (value[pos] < '0' || value[pos] > '9')
        return false;

      number *= 10;
      number += value[pos] - '0';
      pos += 1;
    }

    // Parse fractional part
    double fractDivisor = 1.0;

    while (pos < value.size()) {
      if (value[pos] < '0' || value[pos] > '9')
        return false;

      fractDivisor *= 10;
      number += (value[pos] - '0') / fractDivisor;
      pos += 1;
    }

    // Not super accurate but this should do
    float parsed = float(negate ? -number : number);
    if (!std::isfinite(parsed))
      return false;

    result = parsed;
    return true;
  }


  bool Config::parseOptionValue(
    const std::string&  value,
          Tristate&     result) {
    static const std::array<std::pair<const char*, Tristate>, 3> s_lookup = {{
      { "true",  Tristate::True  },
      { "false", Tristate::False },
      { "auto",  Tristate::Auto  },
    }};

    return parseStringOption(value,
      s_lookup.begin(), s_lookup.end(), result);
  }


  template<typename I, typename V>
  bool Config::parseStringOption(
          std::string   str,
          I             begin,
          I             end,
          V&            value) {
    str = Config::toLower(str);

    for (auto i = begin; i != end; i++) {
      if (str == i->first) {
        value = i->second;
        return true;
      }
    }

    return false;
  }


  Config Config::getAppConfig(const std::string& appName) {
    const Config* config = nullptr;

    if (!config)
      config = findProfile(g_profiles, appName);

    if (config) {
      // Inform the user that we loaded a default config
      Logger::info(str::format("Found built-in config:"));

      for (auto& pair : config->m_options)
        Logger::info(str::format("  ", pair.first, " = ", pair.second));

      return *config;
    }

    return Config();
  }


  Config Config::getUserConfig() {
    Config config;

    // Load either $MULLION_CONFIG_FILE or $PWD/mullion.conf
    std::string filePath = env::getEnvVar("MULLION_CONFIG_FILE");
    std::string confLine = env::getEnvVar("MULLION_CONFIG");

    if (filePath == "")
      filePath = "mullion.conf";

    // Open the file if it exists
    std::ifstream stream(str::topath(filePath.c_str()).c_str());

    if (!stream && confLine.empty())
      return config;

    // Initialize parser context
    ConfigContext ctx;
    ctx.active = true;

    if (stream) {
      // Inform the user that we loaded a file, might
      // help when debugging configuration issues
      const std::string source = str::redactPath(filePath);
      Logger::info(str::format("Found config file: ", source));

      // Parse the file line by line
      std::string line;

      while (std::getline(stream, line))
        parseUserConfigLine(config, ctx, line, source);
    }

    if (!confLine.empty()) {
      // Inform the user that we parsing config from environment, might
      // help when debugging configuration issues
      const auto options = splitOptions(confLine);
      std::string shown;
      for (auto& l : options) {
        size_t assign = l.find('=');
        shown += (shown.empty() ? "" : ";") + str::redactPath(l.substr(0, assign));
        if (assign != l.npos)
          shown += "=" + str::redactPath(l.substr(assign + 1));
      }
      Logger::info(str::format("Found config env: ", shown));

      // the environment applies to this executable, whichever section the file ended in
      ctx.active = true;
      for (auto& l : options)
        parseUserConfigLine(config, ctx, l, "MULLION_CONFIG");
    }

    return config;
  }

  Config &Config::getInstance() {
    // FIXME: it's only a singleton in module but it's used in multiple modules
    static SingletonConfig config;
    return config;
  }

  void Config::logOptions() const {
    if (!m_options.empty()) {
      Logger::info("Effective configuration:");

      for (auto& pair : m_options) {
        auto where = m_sources.find(pair.first);
        auto value = str::redactPath(pair.second);
        if (where != m_sources.end() && !where->second.empty())
          Logger::info(str::format("  ", pair.first, " = ", value, " (from ", where->second, ")"));
        else
          Logger::info(str::format("  ", pair.first, " = ", value));
      }
    }
  }

  std::string Config::toLower(std::string str) {
    std::transform(str.begin(), str.end(), str.begin(),
      [] (unsigned char c) { return (c >= 'A' && c <= 'Z') ? (c + 'a' - 'A') : c; });
    return str;
  }

}
