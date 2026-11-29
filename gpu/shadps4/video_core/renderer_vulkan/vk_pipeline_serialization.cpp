// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <unordered_set>
#include "common/serdes.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Serialization {
/* You should increment versions below once corresponding serialization scheme is changed. */
static constexpr u32 ShaderBinaryVersion = 18u; // psport: alpha to mask, swizzles, DS f32 min/max
static constexpr u32 ShaderMetaVersion = 16u; // psport: alpha to mask runtime info, spec formats
static constexpr u32 PipelineKeyVersion = 9u; // psport: GraphicsPipelineKey::sample_mask

using XfbSource = std::optional<Shader::CopyShaderData::StreamOutBuffer>;

static void WriteXfbSource(Writer& writer, const XfbSource& source) {
    writer.Write(u8(source.has_value()));
    if (source) {
        writer.Write(source->sgpr_pair);
        writer.Write(source->byte_offset);
    }
}

static void ReadXfbSource(Reader& reader, XfbSource& out_source) {
    out_source.reset();
    u8 has_source{};
    reader.Read(has_source);
    if (has_source > 1) {
        reader.ar.MarkCorrupt("a damaged stream-out source flag");
        return;
    }
    if (has_source) {
        Shader::CopyShaderData::StreamOutBuffer source{};
        reader.Read(source.sgpr_pair);
        reader.Read(source.byte_offset);
        out_source = source;
    }
}
} // namespace Serialization

namespace Vulkan {

namespace {
bool IsMotionStage(const Shader::RuntimeInfo& info) {
    switch (info.hw_stage) {
    case Shader::HwStage::Vertex:
        return info.hw.vs.motion_location != 0;
    case Shader::HwStage::Fragment:
        return info.hw.fs.motion_location != 0;
    default:
        return false;
    }
}

bool HasMotionMismatch(const GraphicsPipelineKey& key,
                       std::span<const Shader::RuntimeInfo, MaxShaderStages> runtime_infos) {
    for (u32 stage = 0; stage < MaxShaderStages; ++stage) {
        if (key.stage_hashes[stage] &&
            IsMotionStage(runtime_infos[stage]) != (key.motion_vectors != 0)) {
            return true;
        }
    }
    return false;
}
} // namespace

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
}

void RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash,
                        size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(Serialization::ShaderBinaryVersion);

    meta.Write(perm_hash);
    meta.Write(perm_idx);

    spec.Serialize(ar);
    info.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", perm_hash), ar.TakeOff());
}

void RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", pgm_hash, perm_idx),
                                       std::move(spv));
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                    Shader::StageSpecialization& spec, size_t& perm_idx) {
    Serialization::Reader meta{ar};

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion) {
        return false;
    }

    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != Serialization::ShaderBinaryVersion) {
        return false;
    }

    u64 perm_hash_ar{};
    meta.Read(perm_hash_ar);
    meta.Read(perm_idx);

    spec.Deserialize(ar);
    info.Deserialize(ar);

    // Motion vertex shaders embed session-local buffer device addresses. They must be
    // recompiled for the current allocation, never loaded from a previous process.
    if (info.hw_stage == Shader::HwStage::Vertex && spec.runtime_info.hw.vs.motion_location != 0) {
        return false;
    }

    // psport: only the vertex stage has one; a later stage (geometry) must not clear it.
    if (spec.fetch_shader_data) {
        fetch_shader_data = spec.fetch_shader_data;
    }
    return true;
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar) {
    compute_key.Deserialize(ar);

    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);
    if (ar.IsCorrupt()) {
        return false;
    }

    std::vector<u8> meta_blob;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", compute_key.value), meta_blob);
    if (meta_blob.empty()) {
        return false;
    }

    Serialization::Archive meta_ar{std::move(meta_blob)};

    if (!LoadPipelineStage(meta_ar, 0)) {
        if (meta_ar.IsCorrupt()) {
            ar.MarkCorrupt(meta_ar.CorruptReason());
        }
        return false;
    }

    // psport: built before it is inserted: a pipeline the driver rejects while preloading is a
    // damaged entry and leaves no empty entry behind.
    auto pipeline = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                      pipeline_cache->Handle(), compute_key,
                                                      *sel.infos[0], sel.modules[0], sdata, true);
    if (!pipeline->Handle()) {
        ar.MarkCorrupt("a cached compute pipeline rejected by the driver");
        return false;
    }
    // psport: a damaged cache may list a pipeline twice; the first one stays.
    if (const auto [it, is_new] = compute_pipelines.try_emplace(compute_key); is_new) {
        it.value() = std::move(pipeline);
    } else {
        LOG_ERROR_COUNTED(Render_Vulkan, "Compute pipeline listed twice in the pipeline cache, "
                                         "the second one dropped");
    }

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
    sdata.Write(xfb_stride);
    Serialization::WriteXfbSource(sdata, xfb_source);
    sdata.Write(fragment);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    sdata.Read(multisampling);
    sdata.Read(tcs);
    sdata.Read(tes);
    sdata.Read(xfb_stride);
    Serialization::ReadXfbSource(sdata, xfb_source);
    // psport: the clip distance discard shader is stored after xfb_source; older entries end
    // before it and their pipelines are created without it, as they were.
    if (!ar.IsEoS()) {
        sdata.Read(fragment);
    }
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar) {
    // psport: an entry left half loaded must not lend its stages or fetch shader to this one.
    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.fetch_shader.reset();
    sel.graphics_key.Deserialize(ar);

    GraphicsPipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);
    if (ar.IsCorrupt()) {
        return false;
    }

    for (int stage_idx = 0; stage_idx < MaxShaderStages; ++stage_idx) {
        const auto& hash = sel.graphics_key.stage_hashes[stage_idx];
        if (!hash) {
            continue;
        }

        std::vector<u8> meta_blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", hash), meta_blob);
        if (meta_blob.empty()) {
            return false;
        }

        Serialization::Archive meta_ar{std::move(meta_blob)};

        if (!LoadPipelineStage(meta_ar, stage_idx)) {
            if (meta_ar.IsCorrupt()) {
                ar.MarkCorrupt(meta_ar.CorruptReason());
            }
            return false;
        }
    }

    // psport: shader metadata is stored by HashCombine(pgm_hash, perm_idx). A motion permutation
    // left out of a preload frees its index, and a normal permutation translated in that session
    // takes it and overwrites its metadata and SPIR-V, so this key may now name shaders whose
    // motion state differs from its own. The draw path always builds both from one selection.
    if (HasMotionMismatch(sel.graphics_key, sel.runtime_infos)) {
        ++m_c_motion_mismatches;
        return false;
    }

    auto pipeline = std::make_unique<GraphicsPipeline>(
        instance, scheduler, desc_heap, profile, sel.graphics_key, pipeline_cache->Handle(),
        sel.infos, sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, true);
    if (!pipeline->Handle()) {
        ar.MarkCorrupt("a cached graphics pipeline rejected by the driver");
        return false;
    }
    if (const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key); is_new) {
        it.value() = std::move(pipeline);
    } else {
        LOG_ERROR_COUNTED(Render_Vulkan, "Graphics pipeline listed twice in the pipeline cache, "
                                         "the second one dropped");
    }

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.fetch_shader.reset();

    return true;
}

bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage) {
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t perm_idx{};
    if (!LoadShaderMeta(ar, program->info, sel.fetch_shader, spec, perm_idx) || ar.IsCorrupt()) {
        return false;
    }

    std::vector<u32> spv{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", program->info.pgm_hash, perm_idx),
                                       spv);
    // psport: a SPIR-V binary starts with its magic number and a 5-word header; anything else is
    // a damaged file (crash or power loss while it was written) the driver must not see.
    if (spv.size() < 5 || spv[0] != 0x07230203u) {
        if (!spv.empty()) {
            ar.MarkCorrupt("damaged SPIR-V in the shader cache");
        }
        return false;
    }

    // Permutation hash depends on shader variation index. To prevent collisions, we need insert it
    // at the exact position rather than append

    vk::ShaderModule module{};
    // psport: a module the driver rejects is a damaged entry (WarmUp rebuilds the cache), not a
    // fatal error as in CompileSPV.
    const auto compile = [&] {
        auto [result, created] = instance.GetDevice().createShaderModule(
            {.codeSize = spv.size() * sizeof(u32), .pCode = spv.data()});
        if (result != vk::Result::eSuccess) {
            ar.MarkCorrupt("cached SPIR-V rejected by the driver");
            return vk::ShaderModule{};
        }
        return created;
    };

    auto [it_pgm, new_program] = program_cache.try_emplace(program->info.pgm_hash);
    if (new_program) {
        module = compile();
        if (!module) {
            program_cache.erase(it_pgm);
            return false;
        }
        it_pgm.value() = std::move(program);
    } else {
        const auto& it = std::ranges::find(it_pgm.value()->modules, spec, &Program::Module::spec);
        if (it != it_pgm.value()->modules.end()) {
            // A matching permutation is valid only at its original index. A different index means
            // the store holds entries from more than one cache generation, so this pipeline is
            // left to compile at runtime.
            const auto idx = std::distance(it_pgm.value()->modules.begin(), it);
            if (perm_idx != idx) {
                LOG_WARNING(Render_Vulkan,
                            "Cached permutation {} of {}_{:x} conflicts with index {}, skipping "
                            "preload",
                            perm_idx, program->info.hw_stage, program->info.pgm_hash, idx);
                return false;
            }
            module = it->module;
        } else {
            module = compile();
            if (!module) {
                return false;
            }
        }
    }
    sel.runtime_infos[stage] = spec.runtime_info;
    it_pgm.value()->InsertPermut(module, std::move(spec), perm_idx);

    sel.infos[stage] = &it_pgm.value()->info;
    sel.modules[stage] = module;

    return true;
}

void PipelineCache::WarmUp() {
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }

    Storage::DataBase::Instance().Open();

    // Shader metadata and SPIR-V filenames share permutation indices. After a backend version
    // change, retaining old blobs alongside new ones can associate a valid metadata entry with
    // a different binary at the same index. Migrate the entire cache before loading any modules.
    constexpr std::array<u32, 4> cache_versions{0x42425043u, Serialization::ShaderBinaryVersion,
                                               Serialization::ShaderMetaVersion,
                                               Serialization::PipelineKeyVersion};
    constexpr size_t header_size = sizeof(cache_versions);
    const auto save_profile = [&] {
        std::vector<u8> current(header_size + sizeof(profile));
        std::memcpy(current.data(), cache_versions.data(), header_size);
        std::memcpy(current.data() + header_size, &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(current));
    };
    // Check both compiler/cache versions and the device profile.
    std::vector<u8> profile_data{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
    if (profile_data.empty()) {
        // A missing profile also means any remaining blobs have unknown compatibility.
        Storage::DataBase::Instance().Clear();
        Storage::DataBase::Instance().FinishPreload();

        save_profile();
        return;
    }
    const bool versions_match = profile_data.size() == header_size + sizeof(Shader::Profile) &&
        std::memcmp(profile_data.data(), cache_versions.data(), header_size) == 0;
    Shader::Profile cached_profile{};
    if (versions_match) {
        std::memcpy(&cached_profile, profile_data.data() + header_size, sizeof(cached_profile));
    }
    if (!versions_match || cached_profile != profile) {
        // psport: upstream closed the cache for the session here, so it was never rewritten
        // and every later session compiled every shader again (stutters on each new area).
        // Start a fresh cache for this build and GPU instead.
        LOG_WARNING(Render, "Pipeline cache isn't compatible with current compiler/system: rebuilding it");
        Storage::DataBase::Instance().Clear();
        Storage::DataBase::Instance().FinishPreload();
        save_profile();
        return;
    }

    u32 num_pipelines{};
    u32 num_total_pipelines{};
    u32 num_damaged{};
    m_c_motion_mismatches = 0;

    Storage::DataBase::Instance().ForEachBlob(
        Storage::BlobType::PipelineKey, [&](std::vector<u8>&& data) {
            ++num_total_pipelines;
            // psport: a damaged entry (cut short by a crash or a power loss, or rejected by the
            // driver) used to stop the game at every start until the cache was deleted by hand
            // (issues #28, #38, #39). It is counted here and the cache is rebuilt below.
            Serialization::Archive ar{std::move(data)};
            Serialization::Reader pldata{ar};

            u32 version{};
            pldata.Read(version);
            bool result = false;
            if (!ar.IsCorrupt() && version == Serialization::PipelineKeyVersion) {
                u32 is_compute{};
                pldata.Read(is_compute);
                result = is_compute ? LoadComputePipeline(ar) : LoadGraphicsPipeline(ar);
            }
            if (ar.IsCorrupt()) {
                if (num_damaged++ == 0) {
                    LOG_WARNING(Render, "Pipeline cache: damaged entry ({})", ar.CorruptReason());
                }
                sel.infos.fill(nullptr);
                sel.modules.fill(nullptr);
                sel.fetch_shader.reset();
                return;
            }
            if (result) {
                ++num_pipelines;
            }
        });

    if (num_damaged) {
        // Nothing preloaded is trusted: modules of a damaged entry may sit in programs that later
        // lookups would reuse. Start as with no cache and write a fresh one.
        LOG_WARNING(Render, "Pipeline cache: {} damaged entries, rebuilding it", num_damaged);
        graphics_pipelines.clear();
        compute_pipelines.clear();
        std::unordered_set<VkShaderModule> modules;
        for (const auto& [_, program] : program_cache) {
            if (!program) {
                continue;
            }
            for (const auto& permutation : program->modules) {
                if (permutation.module) {
                    modules.insert(VkShaderModule(permutation.module));
                }
            }
        }
        for (const VkShaderModule module : modules) {
            instance.GetDevice().destroyShaderModule(vk::ShaderModule{module});
        }
        program_cache.clear();
        Storage::DataBase::Instance().Clear();
        Storage::DataBase::Instance().FinishPreload();
        save_profile();
        return;
    }

    LOG_INFO(Render, "Preloaded {} pipelines", num_pipelines);
    if (m_c_motion_mismatches) {
        LOG_WARNING(Render,
                    "Pipeline cache: {} graphics pipelines not preloaded, their motion vectors "
                    "setting differs from their cached shaders'",
                    m_c_motion_mismatches);
    }
    if (num_total_pipelines > num_pipelines) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_total_pipelines - num_pipelines);
    }

    Storage::DataBase::Instance().FinishPreload();
}

void PipelineCache::Sync() {
    Storage::DataBase::Instance().Close();
}

} // namespace Vulkan

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer info{ar};

    info.Write(this, sizeof(InfoPersistent));
    info.Write(flattened_ud_buf);
    // psport: draws read the exports from a preloaded program's Info (alpha to mask, layered
    // depth). The stream-out records are the program's first permutation's, which later
    // permutations are compared against (NoteStreamOutLayout); draws capture with their own
    // permutation's StageSpecialization::xfb_source.
    info.Write(&stores, sizeof(stores));
    const auto& copy = gs_copy_data;
    info.Write(u8(copy.stream_out_parsed));
    info.Write(u32(copy.stream_out_buffers.size()));
    for (const auto& buffer : copy.stream_out_buffers) {
        info.Write(buffer.sgpr_pair);
        info.Write(buffer.byte_offset);
    }
    info.Write(u32(copy.stream_out_stores.size()));
    for (const auto& store : copy.stream_out_stores) {
        info.Write(store.buffer);
        info.Write(store.byte_offset);
        info.Write(u32(store.attr));
        info.Write(store.comp);
    }
    // Last, so that a walker is registered only once the rest of the entry has been read.
    srt_info.Serialize(ar);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};

    info.Read(this, sizeof(Shader::InfoPersistent));
    info.Read(flattened_ud_buf);

    info.Read(&stores, sizeof(stores));
    auto& copy = gs_copy_data;
    u8 is_parsed{};
    info.Read(is_parsed);
    if (is_parsed > 1) {
        ar.MarkCorrupt("a damaged stream-out parse flag");
        return false;
    }
    copy.stream_out_parsed = is_parsed != 0;

    constexpr size_t cb_buffer_record = 2 * sizeof(u32);
    u32 c_buffers{};
    info.Read(c_buffers);
    if (ar.IsCorrupt() || c_buffers > ar.RemainingBytes() / cb_buffer_record) {
        ar.MarkCorrupt("a stream-out buffer count past the end of the entry");
        return false;
    }
    copy.stream_out_buffers.resize(c_buffers);
    for (auto& buffer : copy.stream_out_buffers) {
        info.Read(buffer.sgpr_pair);
        info.Read(buffer.byte_offset);
    }

    constexpr size_t cb_store_record = 4 * sizeof(u32);
    u32 c_stores{};
    info.Read(c_stores);
    if (ar.IsCorrupt() || c_stores > ar.RemainingBytes() / cb_store_record) {
        ar.MarkCorrupt("a stream-out store count past the end of the entry");
        return false;
    }
    copy.stream_out_stores.resize(c_stores);
    for (auto& store : copy.stream_out_stores) {
        u32 attr{};
        info.Read(store.buffer);
        info.Read(store.byte_offset);
        info.Read(attr);
        info.Read(store.comp);
        // StreamOutUnexported is Attribute::Max, the one value past the real attributes.
        if (store.buffer >= c_buffers || attr > u32(IR::Attribute::Max) || store.comp >= 4) {
            ar.MarkCorrupt("a stream-out store out of range");
            return false;
        }
        store.attr = IR::Attribute(attr);
    }
    if (ar.IsCorrupt()) {
        return false;
    }

    return srt_info.Deserialize(ar);
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};
    ar.Grow(6 + attributes.size() * sizeof(VertexAttribute));

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};

    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    fetch.Read(attributes);

    return true;
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer srt{ar};

    srt.Write(this, sizeof(*this));
    if (walker_func_size) {
        srt.Write(reinterpret_cast<void*>(walker_func), walker_func_size);
    }
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};

    srt.Read(this, sizeof(*this));

    if (walker_func_size) {
        // psport: the size is checked before the code is registered (it becomes executable):
        // a cut-short file must not have bytes past its end run as the walker.
        const auto code = ar.CurrPtr();
        ar.Advance(walker_func_size);
        if (ar.IsCorrupt()) {
            walker_func = nullptr;
            return false;
        }
        walker_func = RegisterWalkerCode(code, walker_func_size);
        if (!walker_func) {
            ar.MarkCorrupt("an SRT walker larger than the room left in the walker arena");
            return false;
        }
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer spec{ar};

    spec.Write(start);
    spec.Write(runtime_info);

    spec.Write(bitset.to_string());

    if (fetch_shader_data) {
        spec.Write(sizeof(*fetch_shader_data));
        fetch_shader_data->Serialize(ar);
    } else {
        spec.Write(size_t{0});
    }

    spec.Write(vs_attribs);
    spec.Write(buffers);
    spec.Write(images);
    spec.Write(fmasks);
    spec.Write(samplers);
    spec.Write(xfb_stride);
    Serialization::WriteXfbSource(spec, xfb_source);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader spec{ar};

    spec.Read(start);
    spec.Read(runtime_info);

    std::string bits{};
    spec.Read(bits);
    // psport: std::bitset's string constructor throws on anything but '0' and '1', and WarmUp
    // has no catch: a damaged mask marks the entry instead.
    bitset.reset();
    if (bits.size() != bitset.size()) {
        ar.MarkCorrupt("a stage resource mask of the wrong length");
    }
    for (size_t i = 0; i < bits.size() && !ar.IsCorrupt(); ++i) {
        const char bit = bits[bits.size() - 1 - i];
        if (bit == '1') {
            bitset[i] = true;
        } else if (bit != '0') {
            ar.MarkCorrupt("a damaged stage resource mask");
        }
    }

    u64 fetch_data_size{};
    spec.Read(fetch_data_size);

    if (fetch_data_size) {
        Gcn::FetchShaderData fetch_data;
        fetch_data.Deserialize(ar);
        fetch_shader_data = fetch_data;
    }

    spec.Read(vs_attribs);
    spec.Read(buffers);
    spec.Read(images);
    spec.Read(fmasks);
    spec.Read(samplers);
    spec.Read(xfb_stride);
    Serialization::ReadXfbSource(spec, xfb_source);

    return true;
}

} // namespace Shader
