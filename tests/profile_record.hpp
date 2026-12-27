// the rows of a profile's record (src/mullion/mullion_diag.hpp), for the D3D11 and D3D12 profile tests
#pragma once
#include "trace.hpp"
#include <algorithm>
#include <charconv>
#include <sstream>
#include <string>
#include <vector>

inline std::vector<std::string>
fields(const std::string &line, char separator = '\t') {
  std::vector<std::string> out;
  std::istringstream stream(line);
  for (std::string field; std::getline(stream, field, separator);)
    out.push_back(field);
  return out;
}

inline UINT64
number(const std::string &text) {
  UINT64 value = 0;
  auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  expect(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size(), "invalid number %s", text.c_str());
  return value;
}

// the rows Hitches::Drain writes about once a second, so a short run may have none: a hitch, then the chunks and waits
// that overlap it, and how many events were lost so far. the limits are Hitches's kInterval, kChunks and kWaits
class HitchRows {
public:
  // whether `row` is one of them, checked against the 'frame' rows before it
  bool
  Check(const std::vector<std::string> &row, const std::vector<std::vector<std::string>> &frames) {
    if (row[0] == "hitch") {
      if (!expect(row.size() == 11, "bad hitch row"))
        return true;
      queue_ = row[1];
      number_ = row[2];
      began_ = number(row[3]);
      ended_ = number(row[4]);
      chunks_ = waits_ = 0;
      expect(ended_ > began_ + 33'300'000, "a hitch of %llu ns", (unsigned long long)(ended_ - began_));
      auto presented = [&](const std::string &at) {
        return std::any_of(frames.begin(), frames.end(),
                           [&](auto &frame) { return frame[1] == queue_ && frame[3] == at; });
      };
      expect(presented(row[3]) && presented(row[4]), "a hitch is not between two frames of its queue");
      for (size_t i = 5; i < 8; i++)
        number(row[i]);
      for (size_t i = 8; i < row.size(); i++)
        if (auto work = fields(row[i], ':'); expect(work.size() == 2, "bad hitch calls %s", row[i].c_str()))
          expect(number(work[0]) || !number(work[1]), "hitch calls %s take time without a call", row[i].c_str());
    } else if (row[0] == "hitch-chunk") {
      if (!expect(row.size() == 12, "bad hitch-chunk row"))
        return true;
      expect(row[1] == queue_ && row[2] == number_ && ++chunks_ <= 16, "a chunk without its hitch, or too many");
      const auto began = number(row[4]), committed = number(row[5]), ended = number(row[6]);
      expect(number(row[3]) && began <= committed && committed <= ended, "hitch chunk times reversed");
      expect(began <= ended_ && ended > began_, "a chunk outside its hitch");
      // the GPU's times, and the frame shown last with when: "-" where there is none
      if (row[7] != "-")
        if (auto gpu = fields(row[7], ':'); expect(gpu.size() == 2, "bad hitch chunk GPU times %s", row[7].c_str()))
          expect(number(gpu[0]) <= number(gpu[1]), "hitch chunk GPU times reversed");
      if (row[8] != "-")
        if (auto shown = fields(row[8], ':'); expect(shown.size() == 2, "bad hitch chunk frame %s", row[8].c_str())) {
          expect(number(shown[0]), "hitch chunk shows no frame");
          number(shown[1]);
        }
      for (size_t i = 9; i < row.size(); i++)
        number(row[i]);
    } else if (row[0] == "hitch-wait") {
      if (!expect(row.size() == 7, "bad hitch-wait row"))
        return true;
      expect(row[1] == queue_ && row[2] == number_ && ++waits_ <= 8, "a wait without its hitch, or too many");
      expect(row[3] == "latency" || row[3] == "cpu" || row[3] == "query" || row[3] == "fence" ||
                 row[3] == "drawable",
             "unknown wait %s", row[3].c_str());
      const auto began = number(row[5]);
      expect(number(row[4]) && began <= ended_ && began + number(row[6]) > began_, "a wait outside its hitch");
    } else if (row[0] == "hitch-dropped") {
      if (!expect(row.size() == 2, "bad hitch-dropped row"))
        return true;
      const auto dropped = number(row[1]);
      expect(dropped > dropped_, "lost hitch events did not grow");
      dropped_ = dropped;
    } else {
      return false;
    }
    return true;
  }

private:
  std::string queue_, number_;
  UINT64 began_ = 0, ended_ = 0, dropped_ = 0;
  UINT chunks_ = 0, waits_ = 0;
};
