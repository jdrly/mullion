// contract: every write ResourceInitializer is asked for goes to Metal once, in the command buffer whose number the
// call returns, also where it runs out of room and commits what it has first (mullion_resource_initializer.hpp): a
// texture reused from D3D11TexturePool shows its last contents where one is lost. the library's functions run here,
// the bridge is a fake, and the linker drops what they do not call
#include <windows.h>
// mullion_diag.hpp's, which only a Windows compiler knows
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
DWORD GetCurrentThreadId();
uint64_t GetTickCount64();
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>
#include "mullion_format.hpp"
#include "mullion_resource_initializer.hpp"
#include "util_math.hpp"
// the command heap holds what was there before, never zeros: a command flushed before it is written shows
#define malloc(size) memset(malloc(size), 0xcc, size)
#include "../../src/mullion/mullion_resource_initializer.cpp"
#undef malloc
#include "../../src/mullion/mullion_texture.cpp"

using namespace mullion;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

static obj_handle_t next = 100;
static uint64_t committed = 0;
// the writes of each texture's levels, by the command buffer they are in
static std::map<std::pair<obj_handle_t, unsigned>, std::vector<uint64_t>> writes;
static std::map<obj_handle_t, uint64_t> lengths;
static bool refused = false;
// Metal makes no buffer once, after this many
static int refused_after = -1;
static unsigned fills = 0;

void
NSObject_retain(obj_handle_t) {}
void
NSObject_release(obj_handle_t) {}
obj_handle_t
NSAutoreleasePool_alloc_init() {
  return 0;
}
obj_handle_t
MTLDevice_newCommandQueue(obj_handle_t, uint64_t) {
  return 1;
}
obj_handle_t
MTLDevice_newSharedEvent(obj_handle_t) {
  return 2;
}
uint64_t
MTLSharedEvent_signaledValue(obj_handle_t) {
  return committed;
}
obj_handle_t
MTLCommandQueue_commandBuffer(obj_handle_t) {
  return 3;
}
void
MTLCommandBuffer_encodeSignalEvent(obj_handle_t, obj_handle_t, uint64_t value) {
  EXPECT(value == committed + 1);
}
void
MTLCommandBuffer_commit(obj_handle_t) {
  committed++;
}
obj_handle_t
MTLCommandBuffer_blitCommandEncoder(obj_handle_t) {
  return 4;
}
obj_handle_t
MTLCommandBuffer_renderCommandEncoder(obj_handle_t, WMTRenderPassInfo *info) {
  writes[{info->colors[0].texture, info->colors[0].level}].push_back(committed + 1);
  return 5;
}
void
MTLCommandEncoder_endEncoding(obj_handle_t) {}
void
MTLBlitCommandEncoder_encodeCommands(obj_handle_t, const wmtcmd_base *head) {
  auto write = [](auto *copy) {
    EXPECT(copy->src_offset + uint64_t(copy->bytes_per_row) * copy->size.height <= lengths[copy->src]);
    writes[{copy->dst, copy->level}].push_back(committed + 1);
  };
  for (auto cmd = head; cmd; cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr))
    switch (WMTBlitCommandType(cmd->type)) {
    case WMTBlitCommandNop:
      break;
    case WMTBlitCommandCopyFromBufferToTexture:
      write(reinterpret_cast<const wmtcmd_blit_copy_from_buffer_to_texture *>(cmd));
      break;
    case WMTBlitCommandCopyFromBufferToTextureWithBlitOption:
      write(reinterpret_cast<const wmtcmd_blit_copy_from_buffer_to_texture_withblitoption *>(cmd));
      break;
    case WMTBlitCommandFillBuffer: {
      auto fill = reinterpret_cast<const wmtcmd_blit_fillbuffer *>(cmd);
      EXPECT(fill->buffer && fill->offset + fill->length <= lengths[fill->buffer]);
      fills++;
      break;
    }
    default:
      EXPECT(!"a command nothing wrote");
    }
}
obj_handle_t
MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo *info) {
  if (refused || (refused_after >= 0 && !refused_after--))
    return 0;
  lengths[++next] = info->length;
  return next;
}
void
MTLBuffer_updateContents(obj_handle_t buffer, uint64_t offset, WMTConstMemoryPointer, uint64_t length) {
  EXPECT(offset + length <= lengths[buffer]);
}
obj_handle_t
MTLDevice_newTexture(obj_handle_t, WMTTextureInfo *) {
  return ++next;
}
bool
mullion::memory::Lossy(WMT::Device, const WMTTextureInfo &) {
  return false;
}

// what the functions the linker keeps name, which no texture here comes to
obj_handle_t
MTLDevice_newSharedTexture(obj_handle_t, WMTTextureInfo *) {
  std::abort();
}
obj_handle_t
MTLBuffer_newTexture(obj_handle_t, WMTTextureInfo *, uint64_t, uint64_t) {
  std::abort();
}
void
mullion::Buffer::decRef() {
  std::abort();
}
bool
mullion::memory::Short(WMT::Device) {
  std::abort();
}
uint64_t
GetTickCount64() {
  std::abort();
}
void
mullion::Logger::warn(const std::string &) {}
void
WMTDiagTimeCalls() {}
std::string
mullion::env::getEnvVar(const char *) {
  return {};
}
const trace::Mask &
mullion::trace::Get() {
  static const Mask none;
  return none;
}

static Rc<Texture>
Make(uint32_t width, unsigned levels = 1, bool target = false, WMTPixelFormat format = WMTPixelFormatRGBA8Unorm) {
  WMT::Device device;
  device.handle = 1;
  WMTTextureInfo info{};
  info.pixel_format = format;
  info.width = info.height = width;
  info.depth = info.array_length = info.sample_count = 1;
  info.mipmap_level_count = levels;
  info.type = WMTTextureType2D;
  info.usage = WMTTextureUsageShaderRead;
  if (target)
    info.usage = WMTTextureUsage(info.usage | WMTTextureUsageRenderTarget);
  Rc<Texture> texture = new Texture(info, device, nullptr);
  texture->rename(texture->allocate(TextureAllocationFlag::GpuPrivate));
  return texture;
}

struct Asked {
  Rc<Texture> texture;
  unsigned level;
  uint64_t upload;
};
static void
ExpectWritten(ResourceInitializer &initializer, const std::vector<Asked> &asked, size_t planes = 1) {
  initializer.flushToWait();
  for (auto &[texture, level, upload] : asked) {
    auto &found = writes[{texture->current()->texture().handle, level}];
    EXPECT(found == std::vector<uint64_t>(planes, upload));
  }
}

int
main() {
  WMT::Device device;
  device.handle = 1;
  {
    // the zeros copied grow with the textures, those of one command buffer and those of the next
    ResourceInitializer initializer(device);
    std::vector<Asked> asked;
    for (uint32_t width : {16, 64, 64, 256, 32, 1024})
      for (unsigned level : {0, 1, 2}) {
        auto texture = Make(width, 3);
        asked.push_back({texture, level, initializer.initWithZero(texture.ptr(), texture->current(), 0, level)});
      }
    ExpectWritten(initializer, asked);
  }
  // more commands than one command buffer has room for
  std::vector<uint32_t> data(16 * 16 * 2);
  for (int kind = 0; kind < 4; kind++) {
    committed = 0;
    ResourceInitializer initializer(device);
    std::vector<Asked> asked;
    for (int i = 0; i < 20000; i++) {
      auto format = kind == 3 ? WMTPixelFormatDepth32Float_Stencil8 : WMTPixelFormatRGBA8Unorm;
      auto texture = Make(16, 1, kind == 1, format);
      auto allocation = texture->current();
      auto upload = kind >= 2 ? initializer.initWithData(texture.ptr(), allocation, 0, 0, data.data(),
                                                       kind == 3 ? 128 : 64, 0, 0)
                              : initializer.initWithZero(texture.ptr(), allocation, 0, 0);
      asked.push_back({texture, 0, upload});
    }
    EXPECT(committed);
    ExpectWritten(initializer, asked, kind == 3 ? 2 : 1);
  }
  // Metal makes a buffer for an upload only once what came before it is committed. each is too large to share the
  // block of another
  for (auto [format, texel, planes] : {std::tuple(WMTPixelFormatRGBA8Unorm, 4, 1),
                                       std::tuple(WMTPixelFormatDepth32Float_Stencil8, 8, 2)}) {
    constexpr uint32_t kWidth = 3072;
    std::vector<uint8_t> large(size_t(kWidth) * kWidth * texel);
    for (int made = 0; made < planes; made++) {
      committed = 0;
      ResourceInitializer initializer(device);
      std::vector<Asked> before, asked;
      auto small = Make(16, 1, true), texture = Make(kWidth, 1, false, format);
      before.push_back({small, 0, initializer.initWithZero(small.ptr(), small->current(), 0, 0)});
      refused_after = made;
      asked.push_back({texture, 0,
                       initializer.initWithData(texture.ptr(), texture->current(), 0, 0, large.data(),
                                                kWidth * texel, 0, 0)});
      EXPECT(refused_after == -1 && committed == 1);
      ExpectWritten(initializer, before);
      ExpectWritten(initializer, asked, planes);
    }
  }
  {
    // Metal makes no buffer: the calls return all the same, and write nothing
    committed = 0;
    ResourceInitializer initializer(device);
    refused = true;
    fills = 0;
    auto texture = Make(16), data_texture = Make(16);
    initializer.initWithZero(texture.ptr(), texture->current(), 0, 0);
    initializer.initWithData(data_texture.ptr(), data_texture->current(), 0, 0, data.data(), 64, 0, 0);
    initializer.flushToWait();
    EXPECT(!fills);
    for (auto &empty : {texture, data_texture})
      EXPECT((writes[{empty->current()->texture().handle, 0}].empty()));
    // the zeros are made once it does, and a small upload finds room
    refused = false;
    texture = Make(16);
    ExpectWritten(initializer, {{texture, 0, initializer.initWithZero(texture.ptr(), texture->current(), 0, 0)}});
    EXPECT(fills == 1);
    data_texture = Make(16);
    ExpectWritten(initializer, {{data_texture, 0,
                                 initializer.initWithData(data_texture.ptr(), data_texture->current(), 0, 0,
                                                          data.data(), 64, 0, 0)}});
  }
  std::puts("passed");
}
