#include <cassert>
#include <stddef.h>
#include <cstdint>
#include <queue>
#include <utility>

#include "cap.inc"

struct Entry {
  int allocation;
  uint64_t will_free_at;
};
using Pool = std::queue<Entry>;

static int
buffer(Pool &fifo, uint64_t coherent_seq_id) {
#include "buffer.inc"
  return 0;
}

static int
texture(Pool &fifo, uint64_t coherent_seq_id) {
  int ret = 0;
#include "texture.inc"
  return ret;
}

int
main() {
  for (auto reuse : {buffer, texture}) {
    Pool fifo;
    for (int id = 1; id <= 8; ++id)
      fifo.push({id, 10});
    assert(reuse(fifo, 10) == 1);
    assert(fifo.size() == 2);
    assert(reuse(fifo, 10) == 7);
    assert(reuse(fifo, 10) == 8);
    assert(fifo.empty());

    for (int id = 1; id <= 8; ++id)
      fifo.push({id, id <= 4 ? 10u : 11u});
    assert(reuse(fifo, 10) == 1);
    assert(fifo.size() == 4);
    assert(reuse(fifo, 10) == 0);
    for (int id = 5; id <= 8; ++id) {
      assert(!fifo.empty() && fifo.front().allocation == id);
      fifo.pop();
    }
  }
}
