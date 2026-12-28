// contract: mullion-prewarm.exe (tools/prewarm) hands IMullionPrewarm every shader of a whole stream, however the input
// comes in pieces, and queues nothing of one that is cut short, has a shader that is empty or over 64 MiB, or can't be
// read. a cancel or the timeout, while it reads or builds, leaves out what isn't started, waits for the rest, stores
// it and exits with 3. its @cache and @progress lines are those the app reads
#include "mullion_prewarm.hpp"
#include <cstdlib>
#include <cstring>
#include <mutex>

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

using namespace mullion::prewarm;
using namespace std::chrono_literals;

struct FakePrewarm final : IMullionPrewarm {
  std::mutex mutex;
  // a letter each: I(nfo) L(oad) P(rovide) E(nqueue) C(ancel) F(lush)
  std::string calls;
  std::vector<std::string> shaders;
  std::atomic<bool> *stop_at_poll = nullptr; // set by the second poll
  HRESULT seed = S_OK, provide = S_OK, enqueue = S_OK, poll = S_OK, flush = S_OK;
  UINT queued = 0, polls = 0;
  bool failing = false; // the first pipeline fails
  MULLION_PREWARM_PROGRESS now{};

  HRESULT
  call(char name, HRESULT result = S_OK) {
    std::lock_guard lock(mutex);
    calls += name;
    return result;
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID, void **) override {
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE
  AddRef() override {
    return 1;
  }
  ULONG STDMETHODCALLTYPE
  Release() override {
    return 1;
  }
  HRESULT STDMETHODCALLTYPE
  GetCacheInfo(MULLION_PREWARM_CACHE_INFO *info) override {
    EXPECT(info->Size == sizeof(*info));
    info->AirconvVersion = 42;
    std::strcpy(info->MetalCachePath, "/a b/metal");
    std::strcpy(info->RecipeStorePath, "/c/recipes.db");
    return call('I');
  }
  HRESULT STDMETHODCALLTYPE
  LoadSeed(const void *bytes, UINT64 size, const BYTE sha256[32]) override {
    EXPECT(std::string(static_cast<const char *>(bytes), size) == "seed" && sha256[0] == 0xab && sha256[31] == 0x01);
    return call('L', seed);
  }
  HRESULT STDMETHODCALLTYPE
  ProvideShader(const void *bytes, UINT64 size) override {
    shaders.emplace_back(static_cast<const char *>(bytes), size);
    return call('P', provide);
  }
  HRESULT STDMETHODCALLTYPE
  EnqueueReplay(UINT *count) override {
    *count = now.Pending = queued;
    return call('E', enqueue);
  }
  // one pipeline is done with each poll but the first. a cancel leaves the one that was started
  HRESULT STDMETHODCALLTYPE
  PollProgress(MULLION_PREWARM_PROGRESS *progress) override {
    EXPECT(progress->Size == sizeof(*progress));
    if (polls++ && now.Pending) {
      now.Pending--;
      (failing && !now.Failed ? now.Failed : now.Built)++;
    }
    if (stop_at_poll && polls == 2)
      *stop_at_poll = true;
    *progress = now;
    return poll;
  }
  HRESULT STDMETHODCALLTYPE
  Cancel() override {
    now.Pending = std::min(now.Pending, 1u);
    return call('C');
  }
  HRESULT STDMETHODCALLTYPE
  Flush() override {
    EXPECT(!now.Pending);
    return call('F', flush);
  }
};

static std::string
Record(const std::string &bytes, uint32_t size) {
  std::string record(20, 'h');
  for (int i = 0; i < 4; i++)
    record += char(size >> 8 * i);
  return record + bytes;
}

static std::string
Record(const std::string &bytes) {
  return Record(bytes, uint32_t(bytes.size()));
}

static const std::string kEnd(24, '\0');

// gives `bytes` in pieces of up to `piece`, then `end`
static Read
From(std::string bytes, size_t piece = SIZE_MAX, int64_t end = 0) {
  return [bytes, piece, end, at = size_t(0)](void *to, size_t size) mutable -> int64_t {
    size_t count = std::min({size, piece, bytes.size() - at});
    if (!count)
      return end;
    std::memcpy(to, bytes.data() + at, count);
    at += count;
    return int64_t(count);
  };
}

struct Ran {
  Result result;
  std::string out, err;
};

static Ran
RunWith(
    FakePrewarm &prewarm, Read read, const std::string &seed = {}, const std::atomic<bool> &stop = false,
    std::optional<Clock::time_point> deadline = {}
) {
  char *text[2];
  size_t size[2];
  std::FILE *file[2] = {open_memstream(&text[0], &size[0]), open_memstream(&text[1], &size[1])};
  std::array<BYTE, 32> sha256{};
  sha256[0] = 0xab, sha256[31] = 0x01;
  Ran ran{Run(prewarm, seed, sha256, std::move(read), stop, deadline, file[0], file[1])};
  for (int i : {0, 1}) {
    std::fclose(file[i]);
    (i ? ran.err : ran.out).assign(text[i], size[i]);
    std::free(text[i]);
  }
  return ran;
}

static const std::string kCache = "@cache metal=/a b/metal shader= recipe=/c/recipes.db airconv=42\n";

static void
Streams() {
  const std::string large(100000, 'x'), whole = Record("one") + Record(large) + kEnd;
  for (size_t piece : {size_t(1), size_t(7), size_t(24), SIZE_MAX}) {
    FakePrewarm prewarm;
    prewarm.queued = 2;
    auto ran = RunWith(prewarm, From(whole, piece));
    EXPECT(ran.result.exit == kDone && !ran.result.reading);
    EXPECT(prewarm.calls == "IPPEF");
    EXPECT((prewarm.shaders == std::vector<std::string>{"one", large}));
    EXPECT(ran.out == kCache + "@progress 0 2\n@progress 1 2\n@progress 2 2\n");
  }
  // cut anywhere: between records, in a header, in a shader, in the end
  const std::string two = Record("one") + Record("two") + kEnd;
  for (size_t length = 0; length < two.size(); length++) {
    FakePrewarm prewarm;
    auto ran = RunWith(prewarm, From(two.substr(0, length)));
    EXPECT(ran.result.exit == kError && !ran.result.reading && ran.out == kCache && !ran.err.empty());
    EXPECT(prewarm.calls == "I" + std::string(length >= 54 ? 2 : length >= 27 ? 1 : 0, 'P'));
  }
  // the lengths it refuses it doesn't read
  for (uint32_t size : {0u, (64u << 20) + 1, UINT32_MAX}) {
    FakePrewarm prewarm;
    EXPECT(RunWith(prewarm, From(Record("", size), SIZE_MAX, -1)).err.find("64 MiB") != std::string::npos);
    EXPECT(prewarm.calls == "I");
  }
  FakePrewarm largest;
  EXPECT(RunWith(largest, From(Record(std::string(64 << 20, 'x')) + kEnd)).result.exit == kDone);
  EXPECT(largest.shaders.size() == 1 && largest.shaders[0].size() == 64 << 20);
  FakePrewarm unreadable;
  EXPECT(RunWith(unreadable, From(Record("one"), SIZE_MAX, -1)).result.exit == kError && unreadable.calls == "IP");
}

static void
Outcomes() {
  {
    FakePrewarm prewarm;
    prewarm.enqueue = S_FALSE;
    auto ran = RunWith(prewarm, From(kEnd), "seed");
    EXPECT(ran.result.exit == kDone && prewarm.calls == "ILEF" && ran.out == kCache + "@progress 0 0\n");
  }
  {
    FakePrewarm prewarm;
    prewarm.seed = E_INVALIDARG;
    EXPECT(RunWith(prewarm, From(kEnd), "seed").result.exit == kError && prewarm.calls == "IL");
  }
  {
    FakePrewarm prewarm;
    prewarm.queued = 2;
    prewarm.failing = true;
    prewarm.provide = E_INVALIDARG;
    auto ran = RunWith(prewarm, From(Record("one") + kEnd));
    EXPECT(ran.result.exit == kDone && ran.out == kCache + "@progress 0 2\n@progress 1 2\n@progress 2 2\n");
    EXPECT(ran.err.find("1 shaders were refused") != std::string::npos);
    EXPECT(ran.err.find("1 of 2 pipelines built, 1 failed") != std::string::npos);
  }
  {
    FakePrewarm prewarm;
    prewarm.flush = E_FAIL;
    EXPECT(RunWith(prewarm, From(kEnd)).result.exit == kError);
  }
  {
    FakePrewarm prewarm;
    prewarm.poll = E_FAIL;
    EXPECT(RunWith(prewarm, From(kEnd)).result.exit == kError);
  }
}

static void
Cancels() {
  // while it builds: of 5 one is done and one is started, which is finished
  {
    FakePrewarm prewarm;
    std::atomic<bool> stop = false;
    prewarm.queued = 5;
    prewarm.stop_at_poll = &stop;
    auto ran = RunWith(prewarm, From(Record("one") + kEnd), {}, stop);
    EXPECT(ran.result.exit == kCancelled && !ran.result.reading && prewarm.calls == "IPECF");
    EXPECT(ran.out == kCache + "@progress 0 5\n@progress 1 5\n@progress 2 5\n");
  }
  // while a read waits, which nothing ends: the caller is told that its thread is still there
  for (bool timeout : {false, true}) {
    FakePrewarm prewarm;
    std::atomic<bool> stop = false;
    std::promise<void> waits, ends, ended;
    auto ran = std::async(std::launch::async, [&] {
      auto deadline = timeout ? std::optional(Clock::now() + 200ms) : std::nullopt;
      return RunWith(
          prewarm,
          [&, at = 0](void *to, size_t size) mutable -> int64_t {
            if (!at++) {
              std::memset(to, 'h', size);
              return 1;
            }
            waits.set_value();
            ends.get_future().wait();
            ended.set_value();
            return 0;
          },
          {}, stop, deadline
      );
    });
    waits.get_future().wait();
    if (!timeout)
      stop = true;
    auto done = ran.get();
    EXPECT(done.result.exit == kCancelled && done.result.reading && prewarm.calls == "ICF");
    ends.set_value();
    ended.get_future().wait();
  }
  // between two reads: nothing more is read
  {
    std::atomic<bool> stop = false;
    int shaders = 0;
    auto end = ReadShaders(From(Record("one") + Record("two") + kEnd), stop, [&](auto &) { shaders++, stop = true; });
    EXPECT(end == StreamEnd::Stopped && shaders == 1);
  }
}

static void
CommandLine() {
  const std::wstring sha256 = L"aB" + std::wstring(60, L'0') + L"01";
  auto none = ParseOptions({});
  EXPECT(none && none->seed.empty() && !none->timeout);
  auto all = ParseOptions({L"--timeout", L"90", L"--seed-sha256", sha256, L"--seed", L"Z:\\a b\\\u017e.bin"});
  EXPECT(all && all->seed == L"Z:\\a b\\\u017e.bin" && all->timeout == 90s);
  EXPECT(all->seed_sha256[0] == 0xab && all->seed_sha256[1] == 0 && all->seed_sha256[31] == 1);
  for (std::vector<std::wstring> wrong : std::vector<std::vector<std::wstring>>{
           {L"--seed", L"a"},
           {L"--seed-sha256", sha256},
           {L"--seed", L"", L"--seed-sha256", sha256},
           {L"--seed", L"a", L"--seed-sha256", sha256.substr(1)},
           {L"--seed", L"a", L"--seed-sha256", L"x" + sha256.substr(1)},
           {L"--timeout"},
           {L"--timeout", L"0"},
           {L"--timeout", L"-1"},
           {L"--timeout", L"1s"},
           {L"--timeout", L"9999999999"},
           {L"--help"},
           {L"--other", L"1"},
       })
    EXPECT(!ParseOptions(wrong));
}

int
main() {
  CommandLine();
  Streams();
  Outcomes();
  Cancels();
  std::printf("passed\n");
}
