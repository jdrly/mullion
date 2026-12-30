/*
 * This file is part of DXMT, Copyright (c) 2023 Feifan He
 *
 * Derived from a part of DXVK (originally under zlib License),
 * Copyright (c) 2017 Philip Rebohle
 * Copyright (c) 2019 Joshua Ashton
 *
 * See <https://github.com/doitsujin/dxvk/blob/master/LICENSE>
 */

#include <algorithm>
#include <cctype>

#include "util_string.hpp"

namespace mullion::str {

std::string fromws(const WCHAR *ws) {
  size_t srcLen = length(ws);
  size_t dstLen = transcodeString<char>(nullptr, 0, ws, srcLen);

  std::string result;
  result.resize(dstLen);

  transcodeString(result.data(), dstLen, ws, srcLen);

  return result;
}

std::wstring tows(const char *mbs) {
  size_t srcLen = length(mbs);
  size_t dstLen = transcodeString<wchar_t>(nullptr, 0, mbs, srcLen);

  std::wstring result;
  result.resize(dstLen);

  transcodeString(result.data(), dstLen, mbs, srcLen);

  return result;
}

constexpr char PathSeparators[] = "/\\";
// also what is in front of a relative path: a drive, or in a value whose quote is never closed, other options
constexpr char FolderStarts[] = "/\\:;= \t\r\n";
constexpr char Whitespace[] = " \t\r\n";
constexpr char Redacted[] = "<redacted>";

std::string redactPath(std::string_view path) {
  std::string name(path);
  std::erase(name, '"');
  name.erase(0, name.find_first_not_of(Whitespace));
  name.resize(name.find_last_not_of(Whitespace) + 1);

  bool drive = name.size() >= 2 && std::isalpha(static_cast<unsigned char>(name[0])) && name[1] == ':';
  if (!drive && name.find_first_of(PathSeparators) == std::string::npos)
    return name;
  if (drive)
    name.erase(0, 2);

  // npos + 1 is 0: no folder, or nothing but separators
  name.resize(name.find_last_not_of(PathSeparators) + 1);
  size_t start = name.find_last_of(PathSeparators) + 1;
  std::string last = name.substr(start);

  name.resize(start);
  name.resize(name.find_last_not_of(PathSeparators) + 1);
  std::string folder = name.substr(name.find_last_of(FolderStarts) + 1);
  std::transform(folder.begin(), folder.end(), folder.begin(),
                 [](unsigned char c) { return char(std::tolower(c)); });

  if (last.empty() || folder == "users" || folder == "home")
    return Redacted;
  return std::string(Redacted) + "/" + last;
}

std::string redactText(std::string_view text) {
  size_t separator = text.find_first_of(PathSeparators);
  if (separator == std::string_view::npos)
    return std::string(text);

  size_t start = text.find_last_of(" \t\n\"'(=", separator) + 1;
  return std::string(text.substr(0, start)) + Redacted;
}

} // namespace mullion::str
