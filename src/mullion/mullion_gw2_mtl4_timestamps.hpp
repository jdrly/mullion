#pragma once

#include "mullion_gw2_mtl4.hpp"
#include "mullion_query.hpp"

namespace mullion::gw2 {

// the timestamp queries of a chunk on a Metal 4 queue, as TimestampReadback is for a Metal 3 one's. a Metal 4 counter
// heap has no command buffer to ask whether its samples were written, so the finish thread says so (Completed)
class Mtl4Timestamps {
public:
  Mtl4Timestamps(WMT::Device device, diag::TimestampSamples &pool, uint64_t frequency, uint64_t count) :
      pool_(pool), frequency_(frequency), count_(count) {
    do
      heaps_.push_back(pool_.Take(device, false, true));
    while (heaps_.front() && heaps_.size() * pool_.limit < count_);
  }

  ~Mtl4Timestamps() {
    std::vector<uint64_t> results(count_, TimestampQuery::kCounterErrorValue);
    if (completed_)
      for (const auto &[index, source] : ranges_) {
        auto count = source.end_of_encoder_sample_index - source.start_of_encoder_sample_index + 1;
        WMT::CounterSampleBuffer{source.sample_buffer}.resolveCounterRange(
            source.start_of_encoder_sample_index, count, results.data() + index, count * sizeof(uint64_t)
        );
      }
    for (const auto &[query, index] : queries_)
      query->issue(TimestampNanoseconds(results[index], frequency_));
    for (auto &heap : heaps_)
      if (heap)
        pool_.Return(std::move(heap));
  }

  Mtl4Timestamps(const Mtl4Timestamps &) = delete;
  Mtl4Timestamps &operator=(const Mtl4Timestamps &) = delete;

  void
  Add(Rc<TimestampQuery> &&query, uint64_t index) {
    queries_.push_back({std::move(query), index});
  }

  // where a pass writes the sample `index` as it ends
  WMTSampleBufferAttachmentInfo
  sampleBuffer(uint64_t index) {
    return {heaps_.front() ? heaps_[index / pool_.limit].handle : 0, ~0ull /* MTLCounterDontSample */,
            index % pool_.limit};
  }

  void
  resolve(uint64_t index, const WMTSampleBufferAttachmentInfo &source) {
    if (!source.sample_buffer)
      return;
    auto last = source;
    last.start_of_encoder_sample_index = last.end_of_encoder_sample_index;
    ranges_.push_back({index, last});
  }

  // all of the chunk has run, without an error
  void
  Completed() {
    completed_ = true;
  }

private:
  TimestampQueryList queries_;
  diag::TimestampSamples &pool_;
  std::vector<WMT::Reference<WMT::CounterSampleBuffer>> heaps_;
  std::vector<std::pair<uint64_t, WMTSampleBufferAttachmentInfo>> ranges_;
  uint64_t frequency_, count_;
  bool completed_ = false;
};

// what a chunk's work leaves to be read once it has run
struct ChunkReadbacks : QueryReadbacks {
  std::unique_ptr<Mtl4Timestamps> mtl4_timestamp;
};

} // namespace mullion::gw2
