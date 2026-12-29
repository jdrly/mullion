// contract: a view of winemac.drv's says whether macOS shows its window from each creation of its swap chain to the
// release, also when winemac.drv gives the same view again. a release leaves no observer, whether the main thread had
// put one up yet or not, and the watch keeps no view alive. the functions are winemetal_unix.c's, as C++
// (view_watch_parts.py); AppKit, the Objective-C runtime and winemac.drv are fakes that count references as they do
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#include "winemetal_thunks.h"

#ifndef __APPLE__
#include <pthread.h>
#include <time.h>
// nothing waits here
static int pthread_cond_timedwait_relative_np(pthread_cond_t *, pthread_mutex_t *, const timespec *) { return 0; }
#endif
#include "unix/mullion_occlusion.h"

static std::atomic<int> alive{0};
struct Object {
  std::atomic<int> references{1};
  Object() { alive++; }
  virtual ~Object() { alive--; }
  virtual void dealloc() {}
};
static void
Retain(Object *object) {
  if (object)
    object->references++;
}
static void
Release(Object *object) {
  if (!object || --object->references)
    return;
  object->dealloc();
  delete object;
}

#define nil nullptr
template <typename T> struct Strong;
struct id {
  Object *object;
  id(Object *object = nullptr) : object(object) {}
  template <typename T> id(const Strong<T> &strong) : object(strong.object) {}
  explicit id(obj_handle_t handle) : object(reinterpret_cast<Object *>(uintptr_t(handle))) {}
  explicit operator bool() const { return object; }
};
// a variable that holds an object, which a block that uses it retains
template <typename T> struct Strong {
  T *object;
  Strong(T *object = nullptr) : object(object) { Retain(object); }
  Strong(id other) : Strong(static_cast<T *>(other.object)) {}
  Strong(const Strong &other) : Strong(other.object) {}
  Strong &
  operator=(Strong other) {
    std::swap(object, other.object);
    return *this;
  }
  ~Strong() { Release(object); }
  operator T *() const { return object; }
  T *operator->() const { return object; }
};

using NTSTATUS = int;
enum { STATUS_SUCCESS };
enum { OBJC_ASSOCIATION_RETAIN_NONATOMIC };
enum { NSWindowDidChangeOcclusionStateNotification };
enum { NSWindowOcclusionStateVisible = 2 };
static const char kViewWatch = 0;

struct NSWindow : Object {
  bool shown = true;
};
struct NSView : Object {
  NSWindow *window;
  std::recursive_mutex synchronized;
  std::mutex runtime;
  std::map<const void *, Object *> associated;
  explicit NSView(NSWindow *window) : window(window) {}
  void
  dealloc() override {
    for (auto &[key, object] : associated)
      Release(object);
  }
};
static NSWindow *WindowOf(NSView *view) { return view->window; }
static int OcclusionStateOf(NSWindow *window) { return window && window->shown ? NSWindowOcclusionStateVisible : 0; }

static id
objc_getAssociatedObject(id object, const void *key) {
  auto view = static_cast<NSView *>(object.object);
  std::lock_guard lock(view->runtime);
  auto found = view->associated.find(key);
  return found == view->associated.end() ? nullptr : found->second;
}
static void
objc_setAssociatedObject(id object, const void *key, id value, int) {
  auto view = static_cast<NSView *>(object.object);
  Retain(value.object);
  std::unique_lock lock(view->runtime);
  Object *old = std::exchange(view->associated[key], value.object);
  lock.unlock();
  Release(old);
}
struct Synchronized {
  std::lock_guard<std::recursive_mutex> lock;
  explicit Synchronized(id view) : lock(static_cast<NSView *>(view.object)->synchronized) {}
};

struct NSNotification;
using Block = std::function<void(NSNotification *)>;
struct Observer : Object {
  Block block;
};
struct NSNotificationCenter : Object {
  std::mutex mutex;
  std::vector<Object *> observers;
  int added = 0;
};
static NSNotificationCenter &
Center() {
  static NSNotificationCenter center;
  return center;
}
template <typename T>
static T *
New() {
  if constexpr (std::is_same_v<T, NSNotificationCenter>)
    return &Center();
  else
    return new T();
}

// the main thread, which takes winemac.drv's requests before what is in the dispatch queue
struct Main {
  std::thread::id thread = std::this_thread::get_id();
  std::mutex mutex;
  std::condition_variable done;
  std::deque<std::function<void()>> requests, queue;

  void
  Drain() {
    for (;;) {
      std::function<void()> next;
      {
        std::lock_guard lock(mutex);
        auto &from = requests.empty() ? queue : requests;
        if (from.empty())
          return;
        next = std::move(from.front());
        from.pop_front();
      }
      next();
    }
  }
  void
  Synchronously(const std::function<void()> &request) {
    if (std::this_thread::get_id() == thread)
      return request();
    bool finished = false;
    std::unique_lock lock(mutex);
    requests.push_back([&] {
      request();
      std::lock_guard lock(mutex);
      finished = true;
      done.notify_all();
    });
    done.wait(lock, [&] { return finished; });
  }
};
static Main *main_thread;
static Main *dispatch_get_main_queue() { return main_thread; }
static void
dispatch_async(Main *to, std::function<void()> block) {
  std::lock_guard lock(to->mutex);
  to->queue.push_back(std::move(block));
}

using macdrv_metal_view = NSView *;
struct macdrv_functions_t {
  void (*macdrv_view_release_metal_view)(macdrv_metal_view);
};
static void
ReleaseWineView(macdrv_metal_view view) {
  main_thread->Synchronously([=] { Release(view); });
}
#ifndef RTLD_DEFAULT
#define RTLD_DEFAULT nullptr
#endif
struct Symbol {
  void (*function)(macdrv_metal_view);
  operator macdrv_functions_t *() const { return nullptr; }
  operator decltype(function)() const { return function; }
};
static Symbol Dlsym(void *, const char *) { return {ReleaseWineView}; }

// the messages: to any object, to the notification center with an observer or a block, and to a watch
static id
Send(id to, const char *message) {
  if (!std::strcmp(message, "retain"))
    Retain(to.object);
  else if (!std::strcmp(message, "release"))
    Release(to.object);
  return to;
}
static id
Send(id to, const char *, id observer) {
  auto &center = *static_cast<NSNotificationCenter *>(to.object);
  std::unique_lock lock(center.mutex);
  if (!std::erase(center.observers, observer.object))
    return nil;
  lock.unlock();
  Release(observer.object);
  return nil;
}
static id
Send(id to, const char *, int, std::nullptr_t, std::nullptr_t, Block block) {
  auto &center = *static_cast<NSNotificationCenter *>(to.object);
  auto observer = new Observer;
  observer->block = std::move(block);
  std::lock_guard lock(center.mutex);
  center.observers.push_back(observer);
  center.added++;
  return observer;
}
template <typename T>
static id
Send(const Strong<T> &to, const char *message) {
  if constexpr (requires { to->stop(); })
    if (!std::strcmp(message, "stop"))
      return to->stop(), nil;
  return Send(id(to), message);
}
#include "view_watch_parts.hpp"

namespace {
int failures = 0;
void
Check(const char *what, bool held) {
  std::printf("%s %s\n", held ? "ok  " : "FAIL", what);
  failures += !held;
}

// a window changes, on the main thread
void
Post() {
  std::vector<Block> blocks;
  {
    std::lock_guard lock(Center().mutex);
    for (auto observer : Center().observers)
      blocks.push_back(static_cast<Observer *>(observer)->block);
  }
  for (auto &block : blocks)
    block(nullptr);
}
bool
Occluded(NSView *view) {
  unixcall_metal_view_is_occluded params{};
  params.view = obj_handle_t(uintptr_t(view));
  _MetalView_isOccluded(&params);
  return params.ret;
}
bool
Visible(NSView *view) {
  unixcall_metal_view_wait_visible params{};
  params.view = obj_handle_t(uintptr_t(view));
  _MetalView_waitUntilVisible(&params);
  return params.ret;
}
void
ReleaseView(NSView *view) {
  unixcall_generic_obj_noret params{obj_handle_t(uintptr_t(view))};
  _ReleaseMetalView(&params);
}
} // namespace

int
main() {
  Main main;
  main_thread = &main;
  auto &center = Center();
  NSWindow window;
  const int before = alive;

  {
    auto view = new NSView(&window);
    // winemac.drv's window keeps it past the release
    Retain(view);
    MullionWatchView(view);
    main.Drain();
    window.shown = false;
    Post();
    Check("the first swap chain's window is hidden", Occluded(view) && !Visible(view));
    ReleaseView(view);
    main.Drain();
    Check("a release leaves no observer", center.observers.empty());
    MullionWatchView(view);
    Check("a new swap chain starts visible", !Occluded(view));
    main.Drain();
    Post();
    Check("the second swap chain on the same view hears that its window is hidden", Occluded(view));
    window.shown = true;
    Post();
    Check("and that it is shown", !Occluded(view));
    ReleaseView(view);
    main.Drain();
    Check("nothing is left of the view and its watches", alive == before && center.observers.empty());
  }
  {
    auto view = new NSView(&window);
    MullionWatchView(view);
    center.added = 0;
    ReleaseView(view);
    main.Drain();
    Check("a view released before the main thread came to its observer gets none", !center.added);
    Check("nothing is left of it", alive == before);
  }
  {
    auto view = new NSView(&window);
    MullionWatchView(view);
    main.Drain();
    ReleaseView(view);
    // the view is gone, and the main thread has yet to take the observer down
    Check("a watch keeps no released view alive", alive == before + 2);
    Post();
    main.Drain();
    Check("nothing is left of a view whose window changed after its release", alive == before);
  }
  {
    auto view = new NSView(&window);
    MullionWatchView(view);
    main.Drain();
    Release(view);
    Check("a view that goes without _ReleaseMetalView takes its watch along",
          alive == before && center.observers.empty());
  }
  {
    // two threads make, ask and release swap chains of one view while its window changes
    auto view = new NSView(&window);
    std::atomic<int> running{2};
    std::vector<std::thread> threads;
    for (int i = 0; i < 2; i++)
      threads.emplace_back([&] {
        for (int round = 0; round < 500; round++) {
          Retain(view);
          MullionWatchView(view);
          for (int frame = 0; frame < 4; frame++)
            (void)Occluded(view), (void)Visible(view);
          ReleaseView(view);
        }
        running--;
      });
    while (running) {
      main.Drain();
      Post();
    }
    for (auto &thread : threads)
      thread.join();
    main.Drain();
    Check("swap chains on two threads leave no observer", center.observers.empty());
    MullionWatchView(view);
    main.Drain();
    window.shown = false;
    Post();
    Check("and the next one hears of its window", Occluded(view));
    ReleaseView(view);
    main.Drain();
    Check("nothing is left of them", alive == before);
  }
  std::printf("view_watch: %d failed\n", failures);
  return failures != 0;
}
