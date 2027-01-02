// Metal for Direct3D 11's device, in software. a buffer is host memory, whose address its GPU address is. a command
// buffer keeps what it was told, and no reference to anything it uses, until the GPU runs it: when the queue waits for
// it and GPU::Hold lets it, as late as a GPU can. a draw or dispatch then reads what the application's shaders read
// through the argument tables bound to them, as converted shaders do, and GPU::runs has it
#pragma once
#include "Metal.hpp"
#include "airconv_public.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include <d3d11_4.h>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

// ends the test where it is, with the device's threads still at work
template <typename... Arguments>
[[noreturn]] static void
Fail(const char *what, Arguments... arguments) {
  std::printf("failed: ");
  std::printf(what, arguments...);
  std::printf("\n");
  std::fflush(stdout);
  std::_Exit(1);
}
#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  Fail("%s:%d: %s", __FILE__, __LINE__, #what)

// what an application's shader reads: of each constant buffer its first `rows`, of each raw buffer its first uint, of
// each 2D texture its width, and of each sampler itself
struct ShaderCode {
  uint32_t stage; // D3D10_SB_TOKENIZED_PROGRAM_TYPE
  std::map<uint32_t, uint32_t> rows; // by slot
  std::vector<uint32_t> buffers, textures, samplers; // slots

  size_t
  Arguments() const {
    return buffers.size() + textures.size() + samplers.size();
  }
};
static std::vector<ShaderCode> shaders;

struct Object {
  std::atomic<int> references = 1;
  virtual ~Object() = default;
};
static obj_handle_t
Handle(Object *object) {
  return reinterpret_cast<obj_handle_t>(object);
}
template <typename T>
static T *
Get(obj_handle_t handle) {
  auto object = dynamic_cast<T *>(reinterpret_cast<Object *>(handle));
  EXPECT(object);
  return object;
}
void
NSObject_retain(obj_handle_t handle) {
  reinterpret_cast<Object *>(handle)->references++;
}
void
NSObject_release(obj_handle_t handle) {
  auto object = reinterpret_cast<Object *>(handle);
  if (!--object->references)
    delete object;
}
// what Metal returns without a reference for the caller, until the thread's pool is released
struct Pool : Object {
  static inline thread_local std::vector<obj_handle_t> returned;
  static obj_handle_t
  Return(Object *object) {
    return returned.emplace_back(Handle(object));
  }
  ~Pool() {
    for (auto object : std::exchange(returned, {}))
      NSObject_release(object);
  }
};
obj_handle_t
NSAutoreleasePool_alloc_init() {
  return Handle(new Pool);
}

struct Buffer : Object {
  std::byte *bytes;
  uint64_t length;
  bool owned;
  static inline std::atomic<unsigned> made;
  static inline std::atomic<uint64_t> live; // the bytes of all there are
  ~Buffer() {
    live -= length;
    if (owned)
      std::free(bytes);
  }
  std::byte *
  Range(uint64_t offset, uint64_t size) {
    EXPECT(offset <= length && size <= length - offset);
    return bytes + offset;
  }
};
obj_handle_t
MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo *info) {
  auto buffer = new Buffer;
  buffer->length = info->length;
  if ((buffer->owned = !info->memory.get())) {
    buffer->bytes = static_cast<std::byte *>(std::aligned_alloc(16384, (info->length + 16383) & ~uint64_t(16383)));
    std::memset(buffer->bytes, 0, info->length);
    // the CPU doesn't see a private buffer
    if (!(info->options & WMTResourceStorageModePrivate))
      info->memory.set(buffer->bytes);
  } else {
    buffer->bytes = static_cast<std::byte *>(info->memory.get());
  }
  info->gpu_address = reinterpret_cast<uint64_t>(buffer->bytes);
  Buffer::made++;
  Buffer::live += buffer->length;
  return Handle(buffer);
}
void
MTLBuffer_updateContents(obj_handle_t buffer, uint64_t offset, WMTConstMemoryPointer data, uint64_t length) {
  std::memcpy(Get<Buffer>(buffer)->Range(offset, length), data.get(), length);
}

struct Texture : Object {
  WMTTextureInfo info;
  obj_handle_t parent = 0; // whose memory it is a view of, and which it retains
  ~Texture() {
    if (parent)
      NSObject_release(parent);
  }
  static obj_handle_t
  Make(const WMTTextureInfo &info, obj_handle_t parent = 0) {
    auto texture = new Texture;
    texture->info = info;
    if ((texture->parent = parent))
      NSObject_retain(parent);
    return Handle(texture);
  }
};
obj_handle_t
MTLDevice_newTexture(obj_handle_t, WMTTextureInfo *info) {
  return info->gpu_resource_id = Texture::Make(*info);
}
obj_handle_t
MTLBuffer_newTexture(obj_handle_t buffer, WMTTextureInfo *info, uint64_t, uint64_t) {
  return info->gpu_resource_id = Texture::Make(*info, buffer);
}
obj_handle_t
MTLTexture_newTextureView(
    obj_handle_t texture, WMTPixelFormat, WMTTextureType, uint16_t, uint16_t, uint16_t, uint16_t,
    WMTTextureSwizzleChannels, uint64_t *id
) {
  return *id = Texture::Make(Get<Texture>(texture)->info, texture);
}

struct Sampler : Object {
  WMTSamplerInfo info;
};
obj_handle_t
MTLDevice_newSamplerState(obj_handle_t, WMTSamplerInfo *info) {
  auto sampler = new Sampler;
  sampler->info = *info;
  return info->gpu_resource_id = Handle(sampler);
}

// an upscale's pixels are nobody's to read, and its output a texture as any other
bool
MTLDevice_supportsFXSpatialScaler(obj_handle_t) {
  return true;
}
obj_handle_t
MTLDevice_newSpatialScaler(obj_handle_t, const WMTFXSpatialScalerInfo *, WMTFXSpatialScalerUsage *usage) {
  *usage = {WMTTextureUsageShaderRead, WMTTextureUsageRenderTarget};
  return Handle(new Object);
}
void
MTLCommandBuffer_encodeSpatialScale(obj_handle_t, obj_handle_t, obj_handle_t, obj_handle_t, obj_handle_t) {}

struct Event : Object {
  std::mutex mutex;
  std::condition_variable changed;
  uint64_t value = 0;
};
obj_handle_t
MTLDevice_newSharedEvent(obj_handle_t) {
  return Handle(new Event);
}
uint64_t
MTLSharedEvent_signaledValue(obj_handle_t event) {
  std::lock_guard lock(Get<Event>(event)->mutex);
  return Get<Event>(event)->value;
}
void
MTLSharedEvent_signalValue(obj_handle_t handle, uint64_t value) {
  auto event = Get<Event>(handle);
  std::lock_guard lock(event->mutex);
  event->value = value;
  event->changed.notify_all();
}
bool
MTLSharedEvent_waitUntilSignaledValue(obj_handle_t handle, uint64_t value, uint64_t timeout) {
  auto event = Get<Event>(handle);
  std::unique_lock lock(event->mutex);
  return event->changed.wait_for(lock, std::chrono::milliseconds(timeout), [&] { return event->value >= value; });
}

// the converter makes no code: a converted function is the shaders in it, with the tables each reads and the flags it
// was converted with
struct Converted {
  struct Part {
    uint32_t shader;
    bool second; // of two stages in one function, the one on SM50_BINDING_INDEX_CONSTANT_BUFFER2 and its pair
  };
  std::vector<Part> parts;
  SM50_SHADER_FLAG flags{};
  const Converted *bitcode = this; // the bytes a library is made of
};
struct Function : Object {
  Converted converted;
};
struct Library : Object {
  Converted converted;
};
struct Data : Object {
  std::vector<std::byte> bytes;
};
obj_handle_t
DispatchData_alloc_init(uint64_t bytes, uint64_t length) {
  auto data = new Data;
  auto first = reinterpret_cast<const std::byte *>(bytes);
  data->bytes.assign(first, first + length);
  return Handle(data);
}
obj_handle_t
MTLDevice_newLibrary(obj_handle_t, obj_handle_t data, obj_handle_t *) {
  auto library = new Library;
  // the internal kernels' is empty
  if (auto &bytes = Get<Data>(data)->bytes; !bytes.empty())
    library->converted = **reinterpret_cast<const Converted *const *>(bytes.data());
  return Handle(library);
}
obj_handle_t
MTLLibrary_newFunction(obj_handle_t library, const char *) {
  auto function = new Function;
  function->converted = Get<Library>(library)->converted;
  return Handle(function);
}
struct Pipeline : Object {
  Converted vertex, fragment, object, mesh, compute;
};
static Converted
Code(obj_handle_t function) {
  return function ? Get<Function>(function)->converted : Converted{};
}
obj_handle_t
MTLDevice_newRenderPipelineState(obj_handle_t, const WMTRenderPipelineInfo *info, obj_handle_t *) {
  auto pipeline = new Pipeline;
  pipeline->vertex = Code(info->vertex_function);
  pipeline->fragment = Code(info->fragment_function);
  return Handle(pipeline);
}
obj_handle_t
MTLDevice_newMeshRenderPipelineState(obj_handle_t, const WMTMeshRenderPipelineInfo *info, obj_handle_t *) {
  auto pipeline = new Pipeline;
  pipeline->object = Code(info->object_function);
  pipeline->mesh = Code(info->mesh_function);
  pipeline->fragment = Code(info->fragment_function);
  return Handle(pipeline);
}
obj_handle_t
MTLDevice_newComputePipelineState(obj_handle_t, const WMTComputePipelineInfo *info, obj_handle_t *) {
  auto pipeline = new Pipeline;
  pipeline->compute = Code(info->compute_function);
  return Handle(pipeline);
}

// what one draw or dispatch read. a shader's reads are by stage, and of each kind by slot
struct Run {
  struct Stage {
    std::map<uint32_t, std::vector<std::byte>> constants; // the rows it reads, 0 past the bound range
    std::map<uint32_t, uint32_t> resources; // ~0u of a slot without one
    std::map<uint32_t, const WMTSamplerInfo *> samplers;
    SM50_SHADER_FLAG flags{};
  };
  uint32_t id; // a draw's StartVertexLocation, a dispatch's ThreadGroupCountX
  std::map<uint32_t, Stage> stages;
};

enum class Held { Nothing, GPU, Encoding };
struct GPU {
  static inline std::mutex mutex;
  static inline std::condition_variable changed;
  static inline Held held = Held::Nothing;
  static inline std::vector<Run> runs;
  static inline std::atomic<unsigned> passes; // render passes, but the initializer's

  // the GPU runs nothing, and with Held::Encoding nothing recorded is encoded for it either
  static void
  Hold(Held hold) {
    std::lock_guard lock(mutex);
    held = hold;
    changed.notify_all();
  }
  static void
  WaitWhile(Held least) {
    std::unique_lock lock(mutex);
    changed.wait(lock, [=] { return held < least; });
  }
};

// the buffers of a stage, a render encoder's or a compute encoder's
struct Bindings {
  Buffer *buffers[31] = {};
  uint64_t offsets[31] = {};

  template <typename T>
  const T *
  Read(uint32_t index, uint64_t offset, uint64_t count) const {
    EXPECT(buffers[index]);
    return reinterpret_cast<const T *>(buffers[index]->Range(offsets[index] + offset, count * sizeof(T)));
  }
};

static void
Execute(const Converted &function, const Bindings &bound, Run &run) {
  for (auto [index, second] : function.parts) {
    auto &shader = shaders[index];
    auto &stage = run.stages[shader.stage];
    stage.flags = function.flags;
    if (!shader.rows.empty()) {
      auto table = bound.Read<uint64_t>(
          second ? SM50_BINDING_INDEX_CONSTANT_BUFFER2 : SM50_BINDING_INDEX_CONSTANT_BUFFER, 0, shader.rows.size() * 2
      );
      for (auto [slot, rows] : shader.rows) {
        auto address = *table++, length = *table++;
        auto &read = stage.constants[slot];
        read.resize(rows * 16);
        std::memcpy(read.data(), reinterpret_cast<const void *>(address), std::min<uint64_t>(length, read.size()));
      }
    }
    if (!shader.Arguments())
      continue;
    auto table = bound.Read<uint64_t>(
        second ? SM50_BINDING_INDEX_ARGUMENT_TABLE2 : SM50_BINDING_INDEX_ARGUMENT_TABLE, 0, 3 * shader.Arguments()
    );
    for (auto slot : shader.buffers) {
      stage.resources[slot] = ~0u;
      if (table[1])
        std::memcpy(&stage.resources[slot], reinterpret_cast<const void *>(table[0]), sizeof(uint32_t));
      table += 3;
    }
    for (auto slot : shader.textures) {
      stage.resources[slot] = table[1] & SM50_TEXTURE_METADATA_UNBOUND ? ~0u : Get<Texture>(table[0])->info.width;
      table += 3;
    }
    for (auto slot : shader.samplers) {
      stage.samplers[slot] = &Get<Sampler>(table[0])->info;
      table += 3;
    }
  }
}

struct CommandBuffer : Object {
  std::vector<std::function<void()>> work;
  bool uploads;
  std::atomic<bool> completed = false;
  double began = 0;
};
struct Queue : Object {
  bool uploads; // the initializer's, whose work the GPU does at once
};
obj_handle_t
MTLDevice_newCommandQueue(obj_handle_t, uint64_t buffers) {
  auto queue = new Queue;
  queue->uploads = buffers != 32;
  return Handle(queue);
}
obj_handle_t
MTLCommandQueue_commandBuffer(obj_handle_t queue) {
  auto cmdbuf = new CommandBuffer;
  cmdbuf->uploads = Get<Queue>(queue)->uploads;
  if (!cmdbuf->uploads)
    GPU::WaitWhile(Held::Encoding);
  return Pool::Return(cmdbuf);
}
static void
Complete(CommandBuffer *cmdbuf) {
  for (auto &work : cmdbuf->work)
    work();
  cmdbuf->work.clear();
  cmdbuf->completed = true;
}
void
MTLCommandBuffer_commit(obj_handle_t handle) {
  if (auto cmdbuf = Get<CommandBuffer>(handle); cmdbuf->uploads)
    Complete(cmdbuf);
}
void
MTLCommandBuffer_waitUntilCompleted(obj_handle_t handle) {
  auto cmdbuf = Get<CommandBuffer>(handle);
  if (cmdbuf->completed)
    return;
  GPU::WaitWhile(Held::GPU);
  Complete(cmdbuf);
}
WMTCommandBufferStatus
MTLCommandBuffer_status(obj_handle_t) {
  return WMTCommandBufferStatusCompleted;
}
uint64_t
MTLCommandBuffer_property(obj_handle_t, WMTCommandBufferProperty) {
  return 0;
}
void
MTLCommandBuffer_encodeSignalEvent(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value) {
  Get<CommandBuffer>(cmdbuf)->work.push_back([=] { MTLSharedEvent_signalValue(event, value); });
}
void
MTLCommandBuffer_encodeWaitForEvent(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value) {
  Get<CommandBuffer>(cmdbuf)->work.push_back([=] { EXPECT(MTLSharedEvent_signaledValue(event) >= value); });
}

struct Encoder : Object {
  CommandBuffer *cmdbuf;
  // as the GPU has it when it reaches a command
  struct State {
    Pipeline *pipeline = nullptr;
    Bindings vertex, fragment, object, mesh, compute;
  };
  std::shared_ptr<State> state = std::make_shared<State>();

  static obj_handle_t
  Make(obj_handle_t cmdbuf) {
    auto encoder = new Encoder;
    encoder->cmdbuf = Get<CommandBuffer>(cmdbuf);
    return Pool::Return(encoder);
  }
  void
  Add(std::function<void(State &)> &&work) {
    cmdbuf->work.push_back([state = state, work = std::move(work)] { work(*state); });
  }
  void
  Bind(Bindings State::*stage, obj_handle_t buffer, uint64_t offset, uint32_t index) {
    Add([=](State &state) {
      (state.*stage).buffers[index] = buffer ? Get<Buffer>(buffer) : nullptr;
      (state.*stage).offsets[index] = offset;
    });
  }
  void
  Move(Bindings State::*stage, uint64_t offset, uint32_t index) {
    Add([=](State &state) { (state.*stage).offsets[index] = offset; });
  }
  void
  Draw(std::function<uint32_t(State &)> &&id) {
    Add([id = std::move(id)](State &state) {
      EXPECT(state.pipeline);
      Run run{id(state)};
      Execute(state.pipeline->object, state.object, run);
      Execute(state.pipeline->mesh, state.mesh, run);
      Execute(state.pipeline->vertex, state.vertex, run);
      Execute(state.pipeline->fragment, state.fragment, run);
      Execute(state.pipeline->compute, state.compute, run);
      std::lock_guard lock(GPU::mutex);
      GPU::runs.push_back(std::move(run));
    });
  }
};
obj_handle_t
MTLCommandBuffer_renderCommandEncoder(obj_handle_t cmdbuf, WMTRenderPassInfo *) {
  GPU::passes += !Get<CommandBuffer>(cmdbuf)->uploads;
  return Encoder::Make(cmdbuf);
}
obj_handle_t
MTLCommandBuffer_computeCommandEncoder(obj_handle_t cmdbuf, bool) {
  return Encoder::Make(cmdbuf);
}
obj_handle_t
MTLCommandBuffer_blitCommandEncoder(obj_handle_t cmdbuf) {
  return Encoder::Make(cmdbuf);
}
void
MTLCommandEncoder_endEncoding(obj_handle_t) {}

template <typename Each>
static void
ForEach(const wmtcmd_base *command, Each each) {
  for (; command; command = static_cast<const wmtcmd_base *>(command->next.ptr))
    each(command);
}
void
MTLRenderCommandEncoder_encodeCommands(obj_handle_t handle, const wmtcmd_base *head) {
  auto encoder = Get<Encoder>(handle);
  using State = Encoder::State;
  auto bind = [&](const wmtcmd_base *command, Bindings State::*stage) {
    auto &set = *reinterpret_cast<const wmtcmd_render_setbuffer *>(command);
    encoder->Bind(stage, set.buffer, set.offset, set.index);
  };
  auto move = [&](const wmtcmd_base *command, Bindings State::*stage) {
    auto &set = *reinterpret_cast<const wmtcmd_render_setbufferoffset *>(command);
    encoder->Move(stage, set.offset, set.index);
  };
  // a mesh draw's arguments are in the buffer of its tables
  auto arguments = [&](uint64_t offset) {
    encoder->Draw([=](State &state) {
      auto &bound = state.object;
      EXPECT(bound.buffers[0]);
      return reinterpret_cast<const uint32_t *>(bound.buffers[0]->Range(offset, 16))[2];
    });
  };
  ForEach(head, [&](const wmtcmd_base *command) {
    switch (WMTRenderCommandType(command->type)) {
    case WMTRenderCommandSetVertexBuffer: return bind(command, &State::vertex);
    case WMTRenderCommandSetFragmentBuffer: return bind(command, &State::fragment);
    case WMTRenderCommandSetObjectBuffer: return bind(command, &State::object);
    case WMTRenderCommandSetMeshBuffer: return bind(command, &State::mesh);
    case WMTRenderCommandSetVertexBufferOffset: return move(command, &State::vertex);
    case WMTRenderCommandSetFragmentBufferOffset: return move(command, &State::fragment);
    case WMTRenderCommandSetObjectBufferOffset: return move(command, &State::object);
    case WMTRenderCommandSetMeshBufferOffset: return move(command, &State::mesh);
    case WMTRenderCommandSetPSO: {
      auto pipeline = Get<Pipeline>(reinterpret_cast<const wmtcmd_render_setpso *>(command)->pso);
      return encoder->Add([=](State &state) { state.pipeline = pipeline; });
    }
    case WMTRenderCommandDraw: {
      uint32_t id = reinterpret_cast<const wmtcmd_render_draw *>(command)->vertex_start;
      return encoder->Draw([=](State &) { return id; });
    }
    case WMTRenderCommandMullionGeometryDraw:
    case WMTRenderCommandMullionMeshDraw:
      return arguments(reinterpret_cast<const wmtcmd_render_mullion_geometry_draw *>(command)->draw_arguments_offset);
    case WMTRenderCommandMullionTessellationMeshDraw:
      return arguments(
          reinterpret_cast<const wmtcmd_render_mullion_tessellation_mesh_draw *>(command)->draw_arguments_offset
      );
    case WMTRenderCommandDrawIndexed:
    case WMTRenderCommandDrawIndirect:
    case WMTRenderCommandDrawIndexedIndirect: EXPECT(!"a draw the software GPU doesn't run");
    default: return;
    }
  });
}
void
MTLComputeCommandEncoder_encodeCommands(obj_handle_t handle, const wmtcmd_base *head) {
  auto encoder = Get<Encoder>(handle);
  using State = Encoder::State;
  ForEach(head, [&](const wmtcmd_base *command) {
    switch (WMTComputeCommandType(command->type)) {
    case WMTComputeCommandSetBuffer: {
      auto &set = *reinterpret_cast<const wmtcmd_compute_setbuffer *>(command);
      return encoder->Bind(&State::compute, set.buffer, set.offset, set.index);
    }
    case WMTComputeCommandSetBufferOffset: {
      auto &set = *reinterpret_cast<const wmtcmd_compute_setbufferoffset *>(command);
      return encoder->Move(&State::compute, set.offset, set.index);
    }
    case WMTComputeCommandSetPSO: {
      auto pipeline = Get<Pipeline>(reinterpret_cast<const wmtcmd_compute_setpso *>(command)->pso);
      return encoder->Add([=](State &state) { state.pipeline = pipeline; });
    }
    case WMTComputeCommandDispatch: {
      uint32_t id = reinterpret_cast<const wmtcmd_compute_dispatch *>(command)->size.width;
      return encoder->Draw([=](State &) { return id; });
    }
    default: return;
    }
  });
}
void
MTLBlitCommandEncoder_encodeCommands(obj_handle_t handle, const wmtcmd_base *head) {
  auto encoder = Get<Encoder>(handle);
  ForEach(head, [&](const wmtcmd_base *command) {
    switch (WMTBlitCommandType(command->type)) {
    case WMTBlitCommandCopyFromBufferToBuffer:
      return encoder->Add([copy = *reinterpret_cast<const wmtcmd_blit_copy_from_buffer_to_buffer *>(command)](auto &) {
        std::memcpy(
            Get<Buffer>(copy.dst)->Range(copy.dst_offset, copy.copy_length),
            Get<Buffer>(copy.src)->Range(copy.src_offset, copy.copy_length), copy.copy_length
        );
      });
    case WMTBlitCommandFillBuffer:
      return encoder->Add([fill = *reinterpret_cast<const wmtcmd_blit_fillbuffer *>(command)](auto &) {
        std::memset(Get<Buffer>(fill.buffer)->Range(fill.offset, fill.length), fill.value, fill.length);
      });
    default: return;
    }
  });
}

// the converter. a shader's bytecode is a container of its index in `shaders`, and its error a null one
AIRCONV_API int
SM50Initialize(const void *bytecode, size_t size, sm50_shader_t *shader, MTL_SHADER_REFLECTION *info, sm50_error_t *) {
  uint32_t index;
  std::memcpy(&index, static_cast<const std::byte *>(bytecode) + size - sizeof(index), sizeof(index));
  auto &code = shaders.at(index);
  *info = {};
  info->NumConstantBuffers = code.rows.size();
  info->NumArguments = code.Arguments();
  info->ArgumentTableQwords = 3 * info->NumArguments;
  for (auto [slot, _] : code.rows)
    info->ConstantBufferSlotMask |= 1u << slot;
  for (auto slots : {&code.buffers, &code.textures})
    for (auto slot : *slots)
      (slot < 64 ? info->SRVSlotMaskLo : info->SRVSlotMaskHi) |= uint64_t(1) << (slot & 63);
  for (auto slot : code.samplers)
    info->SamplerSlotMask |= 1u << slot;
  info->NumOutputElement = 1;
  info->ThreadsPerPatch = 1;
  switch (code.stage) {
  case microsoft::D3D10_SB_PIXEL_SHADER:
    info->PixelShader.ValidRenderTargets = 1;
    info->PixelShader.ImplicitSamplers = info->SamplerSlotMask;
    break;
  case microsoft::D3D10_SB_GEOMETRY_SHADER:
    info->GeometryShader.Primitive = microsoft::D3D10_SB_PRIMITIVE_TRIANGLE;
    info->GeometryShader.InstanceCount = info->GeometryShader.MeshInvocations = 1;
    info->GeometryShader.OutputTopology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    info->GeometryShader.GSPassThrough = ~0u;
    break;
  case microsoft::D3D11_SB_HULL_SHADER:
    info->Tessellator = {.MaxFactor = 1, .OutputPrimitive = MTL_TESSELLATOR_OUTPUT_TRIANGLE_CW, .Domain = 2};
    break;
  case microsoft::D3D11_SB_DOMAIN_SHADER: info->PostTessellator.MeshVertexSize = 16; break;
  case microsoft::D3D11_SB_COMPUTE_SHADER: std::fill_n(info->ThreadgroupSize, 3, 1u); break;
  default: break;
  }
  *shader = reinterpret_cast<void *>(uintptr_t(index + 1));
  return 0;
}
AIRCONV_API void
SM50Destroy(sm50_shader_t) {}
static uint32_t
Index(sm50_shader_t shader) {
  return uint32_t(reinterpret_cast<uintptr_t>(shader)) - 1;
}
AIRCONV_API void
SM50GetArgumentsInfo(sm50_shader_t shader, MTL_SM50_SHADER_ARGUMENT *constants, MTL_SM50_SHADER_ARGUMENT *arguments) {
  auto &code = shaders.at(Index(shader));
  uint32_t offset = 0;
  for (auto [slot, _] : code.rows)
    *constants++ = {SM50BindingType::ConstantBuffer, slot, {}, 2 * offset++};
  offset = 0;
  for (auto slot : code.buffers)
    *arguments++ = {SM50BindingType::SRV, slot, MTL_SM50_SHADER_ARGUMENT_BUFFER, 3 * offset++};
  auto texture = MTL_SM50_SHADER_ARGUMENT_TEXTURE | MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP |
                 WMTTextureType2D << MTL_SM50_SHADER_ARGUMENT_TEXTURE_TYPE_SHIFT;
  for (auto slot : code.textures)
    *arguments++ = {SM50BindingType::SRV, slot, MTL_SM50_SHADER_ARGUMENT_FLAG(texture), 3 * offset++};
  for (auto slot : code.samplers)
    *arguments++ = {SM50BindingType::Sampler, slot, {}, 3 * offset++};
}
static int
Convert(
    std::vector<Converted::Part> parts, SM50_SHADER_COMPILATION_ARGUMENT_DATA *arguments, sm50_bitcode_t *bitcode
) {
  while (arguments->type != SM50_SHADER_COMMON)
    arguments = static_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(arguments->next);
  *bitcode = new Converted{std::move(parts), reinterpret_cast<SM50_SHADER_COMMON_DATA *>(arguments)->flags};
  return 0;
}
AIRCONV_API int
SM50Compile(
    sm50_shader_t shader, SM50_SHADER_COMPILATION_ARGUMENT_DATA *arguments, const char *, sm50_bitcode_t *bitcode,
    sm50_error_t *
) {
  return Convert({{Index(shader)}}, arguments, bitcode);
}
AIRCONV_API int
SM50CompileGeometryPipelineVertex(
    sm50_shader_t vertex, sm50_shader_t, SM50_SHADER_COMPILATION_ARGUMENT_DATA *arguments, const char *,
    sm50_bitcode_t *bitcode, sm50_error_t *
) {
  return Convert({{Index(vertex)}}, arguments, bitcode);
}
AIRCONV_API int
SM50CompileGeometryPipelineGeometry(
    sm50_shader_t, sm50_shader_t geometry, SM50_SHADER_COMPILATION_ARGUMENT_DATA *arguments, const char *,
    sm50_bitcode_t *bitcode, sm50_error_t *
) {
  return Convert({{Index(geometry)}}, arguments, bitcode);
}
// the geometry shader that runs after a domain shader, in its mesh stage
static sm50_shader_t
Geometry(SM50_SHADER_COMPILATION_ARGUMENT_DATA *arguments) {
  while (arguments->type != SM50_SHADER_PSO_TESSELLATOR)
    arguments = static_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(arguments->next);
  return reinterpret_cast<SM50_SHADER_PSO_TESSELLATOR_DATA *>(arguments)->geometry;
}
AIRCONV_API int
SM50CompileTessellationPipelineHull(
    sm50_shader_t vertex, sm50_shader_t hull, SM50_SHADER_COMPILATION_ARGUMENT_DATA *arguments, const char *,
    sm50_bitcode_t *bitcode, sm50_error_t *
) {
  return Convert({{Index(vertex), true}, {Index(hull)}}, arguments, bitcode);
}
AIRCONV_API int
SM50CompileTessellationPipelineDomain(
    sm50_shader_t, sm50_shader_t domain, SM50_SHADER_COMPILATION_ARGUMENT_DATA *arguments, const char *,
    sm50_bitcode_t *bitcode, sm50_error_t *
) {
  std::vector<Converted::Part> parts{{Index(domain)}};
  if (auto geometry = Geometry(arguments))
    parts.push_back({Index(geometry), true});
  return Convert(std::move(parts), arguments, bitcode);
}
AIRCONV_API void
SM50GetCompiledBitcode(sm50_bitcode_t bitcode, SM50_COMPILED_BITCODE *data) {
  auto &bytes = static_cast<Converted *>(bitcode)->bitcode;
  *data = {&bytes, sizeof(bytes)};
}
AIRCONV_API void
SM50DestroyBitcode(sm50_bitcode_t bitcode) {
  delete static_cast<Converted *>(bitcode);
}
