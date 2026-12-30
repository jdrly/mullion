#pragma once

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

// str::redactPath and str::redactText (util_string.hpp) for the bridge, which is C: what a log may show of a path, and
// of text with a path in it. the result is a value, so its text lives to the end of the statement that logs it

enum { kRedactedPathMax = 1024 };

struct WMTRedacted {
  char text[kRedactedPathMax + sizeof("<redacted>/")];
};

static inline bool
WMTIsPathSeparator(char c) {
  return c == '/' || c == '\\';
}

static inline struct WMTRedacted
WMTRedactPath(const char *path) {
  const struct WMTRedacted hidden = {"<redacted>"};
  const char *whitespace = " \t\r\n";
  char name[kRedactedPathMax];
  size_t length = 0;
  for (; path && *path; path++) {
    if (*path == '"' || (!length && strchr(whitespace, *path)))
      continue;
    // cut short, another component would be the last
    if (length == sizeof(name) - 1)
      return hidden;
    name[length++] = *path;
  }
  while (length && strchr(whitespace, name[length - 1]))
    length--;
  name[length] = '\0';

  struct WMTRedacted shown;
  bool drive = isalpha((unsigned char)name[0]) && name[1] == ':';
  if (!drive && !strpbrk(name, "/\\")) {
    snprintf(shown.text, sizeof(shown.text), "%s", name);
    return shown;
  }
  while (length && WMTIsPathSeparator(name[length - 1]))
    name[--length] = '\0';

  const char *start = drive ? name + 2 : name;
  const char *last = name + length;
  while (last > start && !WMTIsPathSeparator(last[-1]))
    last--;
  const char *end = last;
  while (end > start && WMTIsPathSeparator(end[-1]))
    end--;
  const char *folder = end;
  while (folder > start && !strchr("/\\:;= \t\r\n", folder[-1]))
    folder--;
  if (!*last || (end - folder == 5 && !strncasecmp(folder, "users", 5)) ||
      (end - folder == 4 && !strncasecmp(folder, "home", 4)))
    return hidden;
  snprintf(shown.text, sizeof(shown.text), "<redacted>/%s", last);
  return shown;
}

static inline struct WMTRedacted
WMTRedactText(const char *text) {
  struct WMTRedacted shown;
  size_t start = strcspn(text, "/\\");
  if (!text[start]) {
    snprintf(shown.text, sizeof(shown.text), "%s", text);
    return shown;
  }
  while (start && !strchr(" \t\n\"'(=", text[start - 1]))
    start--;
  snprintf(shown.text, sizeof(shown.text), "%.*s<redacted>", (int)start, text);
  return shown;
}
