// contract: a frame gives its count back to its own swap chain's semaphore, also when the swap chain went first: an
// object stays while a handle to it is open, and a closed handle's value may name the next object (CloseHandle,
// ReleaseSemaphore). the system is a fake here, which gives a closed handle's value out again at once, as Wine does
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what), std::_Exit(1)

struct Semaphore {
  int owner;
  LONG count, most;
};
static std::mutex system_mutex;
static std::vector<std::optional<Semaphore>> table;
static int next_owner;

static HANDLE
CreateSemaphore(void *, LONG count, LONG most, const char *) {
  std::lock_guard lock(system_mutex);
  size_t at = 0;
  while (at < table.size() && table[at])
    at++;
  if (at == table.size())
    table.emplace_back();
  table[at] = {next_owner, count, most};
  return HANDLE((at + 1) * 4);
}
static Semaphore &
Named(HANDLE handle) {
  auto at = size_t(handle) / 4 - 1;
  EXPECT(at < table.size() && table[at]);
  return *table[at];
}
static BOOL
CloseHandle(HANDLE handle) {
  std::lock_guard lock(system_mutex);
  Named(handle);
  table[size_t(handle) / 4 - 1].reset();
  return true;
}
// whose semaphore got the count
static int
ReleaseSemaphore(HANDLE handle, LONG count) {
  std::lock_guard lock(system_mutex);
  auto &semaphore = Named(handle);
  EXPECT(semaphore.count + count <= semaphore.most);
  semaphore.count += count;
  return semaphore.owner;
}
static size_t
Open() {
  std::lock_guard lock(system_mutex);
  size_t open = 0;
  for (auto &semaphore : table)
    open += bool(semaphore);
  return open;
}

#include "../../src/d3d12/d3d12_latency.hpp"

int
main() {
  using mullion::LatencySemaphore, mullion::MakeLatencySemaphore;
  // with no frame on its way the swap chain's release closes it
  {
    auto semaphore = MakeLatencySemaphore(3, 16);
    EXPECT(Open() == 1 && Named(semaphore.get()).count == 3 && Named(semaphore.get()).most == 16);
  }
  EXPECT(Open() == 0);

  // a swap chain released with frames on their way, and another object made at once
  for (int round = 1; round <= 50; round++) {
    next_owner = round;
    auto swapchain = MakeLatencySemaphore(0, 2);
    std::atomic<bool> gone = false;
    std::vector<std::thread> frames;
    for (int i = 0; i < 2; i++)
      frames.emplace_back([semaphore = swapchain, &gone, round]() mutable {
        if (round % 2)
          while (!gone)
            std::this_thread::yield();
        EXPECT(ReleaseSemaphore(semaphore.get(), 1) == round);
        semaphore = {};
      });
    swapchain = {};
    next_owner = -round;
    auto other = CreateSemaphore(nullptr, 0, 0, nullptr);
    gone = true;
    for (auto &frame : frames)
      frame.join();
    // the last frame closed it
    EXPECT(Open() == 1);
    CloseHandle(other);
  }
  EXPECT(Open() == 0);
  std::puts("passed");
}
