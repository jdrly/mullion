// contract: "Enter ... prevents other threads from simultaneously calling that device's methods (if multithread
// protection is set to true)" and a thread may enter again what it has entered; SetMultithreadProtected "returns true
// if multithread protection was already turned on prior to calling this method" (Microsoft Learn, ID3D11Multithread).
// it may be called while threads are inside: a thread that entered without protection, or whose lock went with the
// protection, gives up no other thread's lock when it leaves, none is left that no thread gives up, and a thread that
// waited until the protection went sees what the one inside did (d3d11_device_mutex)
#include "../../src/d3d11/d3d11_multithread.cpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

// how often the lock has asked for a thread's id, which it does first with protection on. it orders nothing, so TSan
// finds what the lock doesn't order
static std::atomic<unsigned> asked = 0;
uint32_t
mullion::this_thread::get_id() {
  asked.fetch_add(1, std::memory_order_relaxed);
  static std::atomic<uint32_t> next = 0;
  static thread_local uint32_t id = ++next;
  return id;
}

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

using mullion::d3d11_device_mutex;

static void
On(d3d11_device_mutex &mutex, void (d3d11_device_mutex::*act)()) {
  std::thread([&] { (mutex.*act)(); }).join();
}

// only the lock orders the threads' additions, which TSan sees too
static void
Excludes(d3d11_device_mutex &mutex) {
  constexpr unsigned kThreads = 4, kTimes = 2000;
  unsigned calls = 0;
  std::vector<std::thread> threads;
  for (unsigned i = 0; i < kThreads; i++)
    threads.emplace_back([&] {
      for (unsigned n = 0; n < kTimes; n++) {
        std::lock_guard lock(mutex);
        calls++;
        std::lock_guard again(mutex);
        calls++;
      }
    });
  for (auto &thread : threads)
    thread.join();
  EXPECT(calls == kThreads * kTimes * 2);
}

// a thread that enters a protected lock, which it has come to when this returns
static std::thread
Enters(auto enter) {
  const auto before = asked.load(std::memory_order_relaxed);
  std::thread thread(enter);
  while (asked.load(std::memory_order_relaxed) == before)
    std::this_thread::yield();
  return thread;
}

// `leave` runs while another thread is inside: a third still waits for that one
static void
StaysLocked(d3d11_device_mutex &mutex, auto &&leave) {
  std::atomic<bool> inside = false, left = false, entered = false;
  std::thread holder([&] {
    mutex.lock();
    inside = true;
    while (!left)
      std::this_thread::yield();
    inside = false;
    mutex.unlock();
  });
  while (!inside)
    std::this_thread::yield();
  leave();
  auto waiter = Enters([&] {
    mutex.lock();
    EXPECT(!inside);
    entered = true;
    mutex.unlock();
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  EXPECT(!entered);
  left = true;
  holder.join();
  waiter.join();
}

int
main() {
  d3d11_device_mutex mutex;
  EXPECT(!mutex.get_protected());
  // without protection nobody waits
  mutex.lock();
  On(mutex, &d3d11_device_mutex::lock);

  // this thread entered before protection came on, and leaves after another entered
  EXPECT(!mutex.set_protected(true) && mutex.get_protected());
  StaysLocked(mutex, [&] { mutex.unlock(); });
  Excludes(mutex);

  // turning it on again takes nobody's lock
  mutex.lock();
  EXPECT(mutex.set_protected(true));
  mutex.unlock();
  StaysLocked(mutex, [&] { EXPECT(mutex.set_protected(true)); });

  // this thread's lock, taken twice, goes with the protection: others enter at once, and keep their lock when it leaves
  mutex.lock();
  mutex.lock();
  EXPECT(mutex.set_protected(false) && !mutex.get_protected());
  On(mutex, &d3d11_device_mutex::lock);
  EXPECT(!mutex.set_protected(false));
  EXPECT(!mutex.set_protected(true));
  StaysLocked(mutex, [&] {
    mutex.unlock();
    mutex.unlock();
  });
  Excludes(mutex);

  // threads come and go while two others turn it on and off: no lock outlives them
  std::atomic<bool> done = false;
  std::vector<std::thread> threads, switches;
  for (unsigned i = 0; i < 4; i++)
    threads.emplace_back([&] {
      while (!done) {
        std::lock_guard lock(mutex);
        std::lock_guard again(mutex);
      }
    });
  for (unsigned i = 0; i < 2; i++)
    switches.emplace_back([&, i] {
      for (unsigned n = 0; n < 20000; n++)
        mutex.set_protected((n + i) & 1);
    });
  for (auto &thread : switches)
    thread.join();
  done = true;
  for (auto &thread : threads)
    thread.join();
  mutex.set_protected(true);
  Excludes(mutex);

  // one waits while the protection goes
  mutex.lock();
  unsigned calls = 0;
  auto waiter = Enters([&] {
    mutex.lock();
    EXPECT(calls == 1);
  });
  calls++;
  mutex.set_protected(false);
  waiter.join();
  return 0;
}
