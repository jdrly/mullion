#include "d3d12_pipeline.hpp"
#include "d3d12_device.hpp"
#include "d3d12_pipeline_list.hpp"
#include "mullion_qos.hpp"
#include "mullion_shader_cache.hpp"
#include "config/config.hpp"
#include "log/log.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <atomic>
#include <cstring>
#include <unordered_set>

// MULLION_PIPELINE_REPLAY (on unless 0): every pipeline a program creates is written to its shader cache with everything it is
// made of (its description, shaders and root signature), and the first device of a later run makes them all again on
// background threads as it starts, which leaves their converted functions in the cache and their Metal pipelines in
// the pipeline archive: a pipeline the program creates during play is then made from those, not compiled. The
// records live in the cache's table, so they go with its AIRCONV_VERSION. Fossilize's replay, for Metal.
// d3d12.pipelineList: the same threads make the pipelines of a list too (d3d12_pipeline_list.hpp), until a launch has
// found every one of them in the archive's files
namespace mullion::replay {

namespace {

constexpr char kRecordMagic[] = "REPLAYPS";
constexpr char kListMagic[] = "REPLAYLS";
constexpr uint32_t kFormat = 1;
// a list part holds this many keys: each new pipeline writes the part it lands in again, not the whole list
constexpr uint32_t kPart = 256;

thread_local bool replaying = false;

Sha1Digest
RecordKey(const Sha1Digest &pipeline) {
  Sha1HashState h;
  h.update(kRecordMagic, sizeof(kRecordMagic));
  h.update(pipeline);
  return h.final();
}

Sha1Digest
PartKey(uint32_t part) {
  Sha1HashState h;
  h.update(kListMagic, sizeof(kListMagic));
  h.update(part);
  return h.final();
}

struct Writer {
  std::string bytes;
  template <typename T>
  void
  put(const T &value) {
    bytes.append(reinterpret_cast<const char *>(&value), sizeof(T));
  }
  void
  blob(const void *data, size_t size) {
    put(uint64_t(data ? size : 0));
    if (data && size)
      bytes.append(reinterpret_cast<const char *>(data), size);
  }
  void
  text(const char *s) {
    blob(s, s ? strlen(s) + 1 : 0);
  }
};

struct Reader {
  const char *at, *end;
  bool ok = true;
  template <typename T>
  T
  get() {
    T value{};
    if (size_t(end - at) < sizeof(T)) {
      ok = false;
      return value;
    }
    memcpy(&value, at, sizeof(T));
    at += sizeof(T);
    return value;
  }
  // into `keep`, which outlives the description that points into it
  const char *
  blob(std::deque<std::string> &keep, size_t *size = nullptr) {
    auto length = get<uint64_t>();
    if (!ok || uint64_t(end - at) < length) {
      ok = false;
      return nullptr;
    }
    if (size)
      *size = length;
    if (!length)
      return nullptr;
    auto data = keep.emplace_back(at, length).data();
    at += length;
    return data;
  }
};

struct Recorder {
  mullion::mutex mutex;
  bool loaded = false;
  std::unordered_set<Sha1Digest> keys;
  // the list part new keys go to, and what it holds
  uint32_t part = 0;
  std::vector<Sha1Digest> current;
};

Recorder &
TheRecorder() {
  static Recorder recorder;
  return recorder;
}

ShaderCache &
Cache(MTLD3D12Device *device) {
  return ShaderCache::getInstance(WMTMetalVersion(device->GetMetalVersion()));
}

std::vector<Sha1Digest>
ReadPart(WMT::CacheReader reader, uint32_t part, bool &found) {
  std::vector<Sha1Digest> keys;
  found = false;
  auto stored = reader.get(PartKey(part));
  if (!stored)
    return keys;
  std::string bytes(stored.getBytes(nullptr, 0), '\0');
  stored.getBytes(bytes.data(), bytes.size());
  found = true;
  keys.resize(bytes.size() / sizeof(Sha1Digest));
  memcpy(keys.data(), bytes.data(), keys.size() * sizeof(Sha1Digest));
  return keys;
}

// the keys every list part holds, and where the next goes
void
Load(MTLD3D12Device *device, Recorder &recorder) {
  if (recorder.loaded)
    return;
  recorder.loaded = true;
  auto reader = Cache(device).getReader();
  if (!reader)
    return;
  for (uint32_t part = 0;; part++) {
    bool found;
    auto keys = ReadPart(reader, part, found);
    if (!found)
      break;
    recorder.keys.insert(keys.begin(), keys.end());
    recorder.part = part;
    recorder.current = std::move(keys);
  }
  if (recorder.current.size() >= kPart) {
    recorder.part++;
    recorder.current.clear();
  }
}

std::string
Serialize(const PipelineStateStream &stream, MTLD3D12RootSignature *signature) {
  Writer w;
  w.put(kFormat);
  bool compute = stream.desc_cs.CS.pShaderBytecode;
  w.put(uint8_t(compute));
  const char *blob = nullptr;
  UINT blob_size = signature ? signature->GetBlob((const void **)&blob) : 0;
  // a signature the shaders embed is theirs to give again
  bool embedded = compute ? !stream.desc_cs.pRootSignature : !stream.desc_graphics.pRootSignature;
  w.blob(embedded ? nullptr : blob, blob_size);
  if (compute) {
    auto desc = stream.desc_cs;
    desc.pRootSignature = nullptr;
    desc.CS = {};
    desc.CachedPSO = {};
    w.put(desc);
    w.blob(stream.desc_cs.CS.pShaderBytecode, stream.desc_cs.CS.BytecodeLength);
    return std::move(w.bytes);
  }
  auto &g = stream.desc_graphics;
  auto desc = g;
  desc.pRootSignature = nullptr;
  desc.VS = desc.PS = desc.DS = desc.HS = desc.GS = {};
  desc.StreamOutput.pSODeclaration = nullptr;
  desc.StreamOutput.pBufferStrides = nullptr;
  desc.InputLayout.pInputElementDescs = nullptr;
  desc.CachedPSO = {};
  w.put(desc);
  for (auto code : {g.VS, g.PS, g.DS, g.HS, g.GS, stream.desc_as, stream.desc_ms})
    w.blob(code.pShaderBytecode, code.BytecodeLength);
  for (UINT i = 0; i < g.StreamOutput.NumEntries; i++) {
    auto entry = g.StreamOutput.pSODeclaration[i];
    w.text(entry.SemanticName);
    entry.SemanticName = nullptr;
    w.put(entry);
  }
  w.blob(g.StreamOutput.pBufferStrides, g.StreamOutput.NumStrides * sizeof(UINT));
  for (UINT i = 0; i < g.InputLayout.NumElements; i++) {
    auto element = g.InputLayout.pInputElementDescs[i];
    w.text(element.SemanticName);
    element.SemanticName = nullptr;
    w.put(element);
  }
  w.put(uint8_t(stream.depth_bounds));
  w.put(uint8_t(stream.depth_stencil2.has_value()));
  if (stream.depth_stencil2)
    w.put(*stream.depth_stencil2);
  return std::move(w.bytes);
}

// makes a pipeline and waits for Metal's compile of it, which puts it in the archive: false when there is no Metal
// pipeline after that. one released before its compile begins is never compiled
template <typename Pipeline>
bool
Compiled(MTLD3D12Device *device, const PipelineStateStream &stream) {
  Com<ID3D12PipelineState> made;
  if (FAILED(stream.Create(device, __uuidof(ID3D12PipelineState), (void **)&made)) || !made)
    return false;
  auto pipeline = static_cast<Pipeline *>(made.ptr());
  pipeline->WaitPipeline();
  return bool(pipeline->pso);
}

// a recorded pipeline, made again: false when the record is not whole or not of this build's format
bool
Make(MTLD3D12Device *device, const std::string &bytes) {
  Reader r{bytes.data(), bytes.data() + bytes.size()};
  std::deque<std::string> keep;
  if (r.get<uint32_t>() != kFormat || !r.ok)
    return false;
  bool compute = r.get<uint8_t>();
  size_t signature_size = 0;
  auto signature_blob = r.blob(keep, &signature_size);
  if (!r.ok)
    return false;
  Com<ID3D12RootSignature> signature;
  if (signature_blob &&
      FAILED(device->CreateRootSignature(0, signature_blob, signature_size, __uuidof(ID3D12RootSignature),
                                         (void **)&signature)))
    return false;
  PipelineStateStream stream{};
  auto code = [&](D3D12_SHADER_BYTECODE &into) {
    size_t size = 0;
    into.pShaderBytecode = r.blob(keep, &size);
    into.BytecodeLength = size;
  };
  if (compute) {
    stream.desc_cs = r.get<D3D12_COMPUTE_PIPELINE_STATE_DESC>();
    code(stream.desc_cs.CS);
    stream.desc_cs.pRootSignature = signature.ptr();
  } else {
    auto &g = stream.desc_graphics;
    g = r.get<D3D12_GRAPHICS_PIPELINE_STATE_DESC>();
    for (auto into : {&g.VS, &g.PS, &g.DS, &g.HS, &g.GS, &stream.desc_as, &stream.desc_ms})
      code(*into);
    std::vector<D3D12_SO_DECLARATION_ENTRY> outputs(g.StreamOutput.NumEntries);
    for (auto &entry : outputs) {
      auto name = r.blob(keep);
      entry = r.get<D3D12_SO_DECLARATION_ENTRY>();
      entry.SemanticName = name;
    }
    g.StreamOutput.pSODeclaration = outputs.data();
    size_t strides_size = 0;
    g.StreamOutput.pBufferStrides = (const UINT *)r.blob(keep, &strides_size);
    if (strides_size != g.StreamOutput.NumStrides * sizeof(UINT))
      return false;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements(g.InputLayout.NumElements);
    for (auto &element : elements) {
      auto name = r.blob(keep);
      element = r.get<D3D12_INPUT_ELEMENT_DESC>();
      element.SemanticName = name;
    }
    g.InputLayout.pInputElementDescs = elements.data();
    stream.depth_bounds = r.get<uint8_t>();
    if (r.get<uint8_t>())
      stream.depth_stencil2 = r.get<D3D12_DEPTH_STENCIL_DESC2>();
    g.pRootSignature = signature.ptr();
    if (!r.ok || r.at != r.end)
      return false;
    return Compiled<MTLD3D12GraphicsPipelineState>(device, stream);
  }
  return r.ok && r.at == r.end && Compiled<MTLD3D12ComputePipelineState>(device, stream);
}

// a pipeline list's work in this launch
struct ListWork {
  pipeline_list::List list;
  Sha1Digest key;
  pipeline_list::ListStamp stamp;
  // the list's shaders and root signatures, empty and null where there is none
  std::vector<std::string> shaders;
  std::vector<Com<ID3D12RootSignature>> signatures;
  // the pipelines whose shaders the program's files hold
  std::vector<uint32_t> planned;
  // one of those files is there and can't be read, so a later launch may find more
  bool unread = false;
  std::atomic<size_t> ready{0}, missed{0};
};

// the list d3d12.pipelineList names, with what this launch has to do of it: null when that is nothing, or the list
// can't be used
std::unique_ptr<ListWork>
OpenList(MTLD3D12Device *device, const std::string &path) {
  using namespace pipeline_list;
  auto refuse = [&](const std::string &why) {
    WARN("d3d12.pipelineList: ", path, " is not used: ", why);
    return nullptr;
  };
  auto files = device->ArchiveFiles();
  auto reader = Cache(device).getReader();
  if (!files || !reader)
    return refuse("the program has no pipeline archive");
  auto bytes = ReadFile(path, kMostListBytes);
  if (!bytes)
    return refuse("it can't be read");
  std::string error;
  auto list = Parse(*bytes, error);
  if (!list)
    return refuse(error);
  bytes.reset();
  auto folder = env::getExePath();
  folder.resize(folder.find_last_of(env::PlatformDirSlash) + 1);
  if (folder.empty())
    return refuse("the program's folder is not known");
  std::vector<ModuleFile> modules;
  for (auto &name : list->modules)
    modules.push_back(FileOf(folder, name));
  Sha1HashState made_by;
  made_by.update(ShaderCacheVersion());
  made_by.update(device->GetGPUModel());
  made_by.update(FixedSamplers());
  auto key = StampKey(device->ArchiveKey(made_by.final()), *list, modules);
  auto stamp = ListStamp::None;
  if (auto stored = reader.get(key)) {
    std::string record(stored.getBytes(nullptr, 0), '\0');
    stored.getBytes(record.data(), record.size());
    stamp = ReadStamp(record, *files);
  }
  if (stamp == ListStamp::Verified)
    return nullptr;
  auto work = std::make_unique<ListWork>();
  work->list = std::move(*list);
  work->key = key;
  work->stamp = stamp;
  work->shaders.resize(work->list.shaders.size());
  size_t absent = 0;
  for (uint32_t i = 0; i < modules.size(); i++)
    if (auto module = ReadFile(folder + modules[i].name, kMostModuleBytes))
      FindShaders(work->list, i, *module, work->shaders);
    else
      absent++, work->unread |= modules[i].size != 0;
  for (auto &blob : work->list.signatures)
    if (auto &signature = work->signatures.emplace_back(); FAILED(
            device->CreateRootSignature(0, blob.data(), blob.size(), __uuidof(ID3D12RootSignature), (void **)&signature)
        ))
      signature = nullptr;
  for (uint32_t i = 0; i < work->list.pipelines.size(); i++) {
    auto &pipeline = work->list.pipelines[i];
    if (!work->shaders[pipeline.vertex].empty() && (pipeline.pixel == kNone || !work->shaders[pipeline.pixel].empty()))
      work->planned.push_back(i);
  }
  if (auto found = work->shaders.size() - std::ranges::count(work->shaders, std::string());
      found < work->shaders.size() || absent)
    WARN(
        "d3d12.pipelineList: the program's files hold ", found, " of ", work->shaders.size(), " shaders (", absent,
        " of ", modules.size(), " files can't be read): ", work->planned.size(), " of ", work->list.pipelines.size(),
        " pipelines are made"
    );
  return work;
}

// solid fill with no culling and no depth or stencil test, whatever the program's own pipeline has: Metal takes those
// at a draw, and what Mullion compiles for them in rarer cases the list leaves out (PIPELINE-LIST.md)
bool
MakeListed(MTLD3D12Device *device, const ListWork &work, const pipeline_list::Pipeline &pipeline) {
  auto &state = work.list.states[pipeline.state];
  auto &layout = work.list.layouts[pipeline.layout];
  if (!work.signatures[pipeline.signature])
    return false;
  std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
  for (auto &element : layout)
    elements.push_back(
        {element.semantic.c_str(), element.index, DXGI_FORMAT(element.format), element.slot, element.offset,
         D3D12_INPUT_CLASSIFICATION(element.classification), element.rate}
    );
  PipelineStateStream stream{};
  auto &desc = stream.desc_graphics;
  desc.pRootSignature = work.signatures[pipeline.signature].ptr();
  auto &vertex = work.shaders[pipeline.vertex];
  desc.VS = {vertex.data(), vertex.size()};
  if (pipeline.pixel != pipeline_list::kNone)
    desc.PS = {work.shaders[pipeline.pixel].data(), work.shaders[pipeline.pixel].size()};
  auto &blend = state.blend;
  desc.BlendState.AlphaToCoverageEnable = state.alpha_to_coverage;
  desc.BlendState.RenderTarget[0] = {
      blend.enabled,
      blend.logic,
      D3D12_BLEND(blend.source),
      D3D12_BLEND(blend.destination),
      D3D12_BLEND_OP(blend.operation),
      D3D12_BLEND(blend.source_alpha),
      D3D12_BLEND(blend.destination_alpha),
      D3D12_BLEND_OP(blend.operation_alpha),
      D3D12_LOGIC_OP(blend.logic_operation),
      blend.write_mask
  };
  desc.SampleMask = state.sample_mask;
  desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  desc.DepthStencilState.FrontFace = desc.DepthStencilState.BackFace = {
      D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS
  };
  desc.InputLayout = {elements.data(), UINT(elements.size())};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE(state.topology);
  desc.NumRenderTargets = state.formats.size();
  for (size_t i = 0; i < state.formats.size(); i++)
    desc.RTVFormats[i] = DXGI_FORMAT(state.formats[i]);
  desc.DSVFormat = DXGI_FORMAT(state.depth_format);
  desc.SampleDesc.Count = state.samples;
  stream.depth_bounds = state.depth_bounds;
  return Compiled<MTLD3D12GraphicsPipelineState>(device, stream);
}

// what the list's pipelines came to, and the stamp the next launch finds
void
SettleList(MTLD3D12Device *device, const ListWork &work) {
  using namespace pipeline_list;
  size_t planned = work.planned.size(), ready = work.ready, missed = work.missed;
  bool written = device->FlushArchive() && !work.unread;
  auto stamp = NextStamp(work.stamp, {planned, ready, missed, written});
  if (auto writer = Cache(device).getWriter(); writer && stamp != ListStamp::None) {
    auto record = StampRecord(stamp, device->ArchiveFiles().value_or(0));
    writer.set(work.key, WMT::MakeDispatchData(record.data(), record.size()));
  }
  constexpr const char *kStamps[] = {"to be built", "built", "verified"};
  Logger::info(
      str::format(
          "d3d12.pipelineList: ", ready, " of ", planned, " pipelines are ready, ", missed, " were compiled, ",
          written ? "all are" : "not all are", " in the archive's files; the list was ", kStamps[uint32_t(work.stamp)],
          " and is ", kStamps[uint32_t(stamp)]
      )
  );
}

std::vector<Sha1Digest>
RecordedKeys(MTLD3D12Device *device) {
  std::vector<Sha1Digest> keys;
  auto reader = Cache(device).getReader();
  for (uint32_t part = 0; reader; part++) {
    bool found;
    auto some = ReadPart(reader, part, found);
    if (!found)
      break;
    keys.insert(keys.end(), some.begin(), some.end());
  }
  return keys;
}

bool
MakeRecorded(MTLD3D12Device *device, const Sha1Digest &key) {
  auto stored = Cache(device).getReader().get(RecordKey(key));
  if (!stored)
    return false;
  std::string bytes(stored.getBytes(nullptr, 0), '\0');
  stored.getBytes(bytes.data(), bytes.size());
  if (bytes.size() <= sizeof(Sha1Digest))
    return false;
  size_t body = bytes.size() - sizeof(Sha1Digest);
  if (memcmp(Sha1HashState::compute(bytes.data(), body).data, bytes.data() + body, sizeof(Sha1Digest)))
    return false;
  bytes.resize(body);
  return Make(device, bytes);
}

// makes the recorded pipelines, then the list's, on threads of its own
void
MakeAll(MTLD3D12Device *device, const std::string &path) {
  auto keys = Enabled() ? RecordedKeys(device) : std::vector<Sha1Digest>();
  auto list = path.empty() ? nullptr : OpenList(device, path);
  size_t listed = list ? list->planned.size() : 0;
  // a list no launch has built is what the player is about to wait for: it takes half the CPUs, as the compiles a draw
  // waits for do (utility). all else has a quarter, at background QoS. MULLION_PIPELINE_REPLAY=N: N threads
  bool first = listed && list->stamp == pipeline_list::ListStamp::None;
  auto count = atoi(env::getEnvVar("MULLION_PIPELINE_REPLAY").c_str());
  if (count <= 1)
    count = std::max<int>(1, mullion::thread::hardware_concurrency() / (first ? 2 : 4));
  if (keys.size())
    WARN("MULLION_PIPELINE_REPLAY: making ", keys.size(), " recorded pipelines on ", count, " threads");
  if (listed)
    Logger::info(str::format("d3d12.pipelineList: making ", listed, " pipelines on ", count, " threads"));
  std::atomic<size_t> next{0}, made{0};
  auto start = std::chrono::steady_clock::now();
  std::vector<mullion::thread> threads;
  for (int i = 0; i < count && keys.size() + listed; i++)
    threads.emplace_back([&] {
      SetThreadPriority(GetCurrentThread(), first ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_LOWEST);
      first ? qos::Compile() : qos::Background();
      replaying = true;
      DeferredPipeline::OwnCompiles() = true;
      auto &disk = MTLD3D12Device::DiskLookup::OfThread();
      for (size_t at; (at = next++) < keys.size() + listed;) {
        if (at < keys.size()) {
          made += MakeRecorded(device, keys[at]);
          continue;
        }
        disk = {.only = list->stamp == pipeline_list::ListStamp::Built};
        list->ready += MakeListed(device, *list, list->list.pipelines[list->planned[at - keys.size()]]);
        list->missed += disk.missed != 0;
        disk = {};
      }
    });
  for (auto &thread : threads)
    thread.join();
  if (keys.size())
    WARN(
        "MULLION_PIPELINE_REPLAY: made ", made.load(), " pipelines, ", keys.size() - made.load(), " failed, in ",
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count(), " ms"
    );
  if (list)
    SettleList(device, *list);
}

} // namespace

bool
Enabled() {
  static const bool on = [] {
    return env::getEnvVar("MULLION_PIPELINE_REPLAY") != "0";
  }();
  return on;
}

void
Record(MTLD3D12Device *device, const PipelineStateStream &stream, ID3D12RootSignature *signature, const Sha1Digest &key) {
  if (!Enabled() || replaying)
    return;
  auto writer = Cache(device).getWriter();
  if (!writer)
    return;
  auto &recorder = TheRecorder();
  {
    std::lock_guard lock(recorder.mutex);
    Load(device, recorder);
    if (!recorder.keys.insert(key).second)
      return;
  }
  auto bytes = Serialize(stream, static_cast<MTLD3D12RootSignature *>(signature));
  auto digest = Sha1HashState::compute(bytes.data(), bytes.size());
  bytes.append(reinterpret_cast<const char *>(digest.data), sizeof(digest));
  // the record before the list that names it, in the writer's order
  writer.set(RecordKey(key), WMT::MakeDispatchData(bytes.data(), bytes.size()));
  std::lock_guard lock(recorder.mutex);
  recorder.current.push_back(key);
  writer.set(PartKey(recorder.part),
             WMT::MakeDispatchData(recorder.current.data(), recorder.current.size() * sizeof(Sha1Digest)));
  if (recorder.current.size() >= kPart) {
    recorder.part++;
    recorder.current.clear();
  }
}

void
Prebuild(MTLD3D12Device *device) {
  static std::atomic<bool> started{false};
  auto list = Config::getInstance().getOption<std::string>("d3d12.pipelineList", "");
  if ((!Enabled() && list.empty()) || started.exchange(true))
    return;
  mullion::thread([held = Com<MTLD3D12Device>(device), list] {
    env::setThreadName("mullion-prebuild");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    qos::Compile();
    MakeAll(held.ptr(), list);
  }).detach();
}

} // namespace mullion::replay
