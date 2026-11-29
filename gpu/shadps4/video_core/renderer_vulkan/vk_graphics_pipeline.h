// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <boost/container/static_vector.hpp>
#include <xxhash.h>

#include "shader_recompiler/frontend/fetch_shader.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_depth.h"
#include "video_core/amdgpu/regs_primitive.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"

namespace VideoCore {
class BufferCache;
class TextureCache;
} // namespace VideoCore

namespace Vulkan {

static constexpr u32 MaxShaderStages = static_cast<u32>(Shader::SwStage::NumLogicalStages);
static constexpr u32 MaxVertexBufferCount = 32;

class Instance;
class Scheduler;
class DescriptorHeap;

template <typename T>
using VertexInputs = boost::container::static_vector<T, MaxVertexBufferCount>;

struct GraphicsPipelineKey {
    std::array<size_t, MaxShaderStages> stage_hashes;
    std::array<vk::Format, MaxVertexBufferCount> vertex_buffer_formats;
    u32 patch_control_points;
    u32 num_color_attachments;
    std::array<Shader::PsColorBuffer, AmdGpu::NUM_COLOR_BUFFERS> color_buffers;
    std::array<AmdGpu::BlendControl, AmdGpu::NUM_COLOR_BUFFERS> blend_controls;
    std::array<vk::ColorComponentFlags, AmdGpu::NUM_COLOR_BUFFERS> write_masks;
    AmdGpu::ColorBufferMask cb_shader_mask;
    AmdGpu::ColorControl::LogicOp logic_op;
    u8 num_samples;
    u8 depth_samples;
    std::array<u8, AmdGpu::NUM_COLOR_BUFFERS> color_samples;
    // psport: every byte is a named member because the key is hashed, compared and saved as raw
    // bytes while a C++ copy need not keep padding or unused bitfield bits; a copy (build queue,
    // preload job, map entry) with other bytes there missed its cache entry, and after a fresh
    // cache a draw could stay without its pipeline for the whole session.
    std::array<u8, 2> unused_after_samples;
    u32 mrt_mask;
    u32 motion_vectors = 0;
    union {
        struct {
            AmdGpu::DepthBuffer::ZFormat z_format : 2;
            AmdGpu::DepthBuffer::StencilFormat stencil_format : 1;
            u32 depth_clamp_enable : 1;
            u32 alpha_to_coverage : 1;
        };
        u32 depth_bits;
    };
    union {
        struct {
            AmdGpu::PrimitiveType prim_type : 5;
            AmdGpu::PolygonMode polygon_mode : 2;
            AmdGpu::ClipSpace clip_space : 1;
            AmdGpu::ProvokingVtxLast provoking_vtx_last : 1;
            u32 depth_clip_enable : 1;
        };
        u32 raster_bits;
    };
    u32 unused_tail;

    GraphicsPipelineKey() {
        std::memset(this, 0, sizeof(*this));
    }

    bool operator==(const GraphicsPipelineKey& key) const noexcept {
        return std::memcmp(this, &key, sizeof(key)) == 0;
    }

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};
// psport: 352 is the sum of the member sizes, so any padding the compiler adds fails here.
static_assert(sizeof(GraphicsPipelineKey) == 352 &&
                  offsetof(GraphicsPipelineKey, mrt_mask) ==
                      offsetof(GraphicsPipelineKey, unused_after_samples) + 2 &&
                  offsetof(GraphicsPipelineKey, unused_tail) + sizeof(u32) ==
                      sizeof(GraphicsPipelineKey),
              "GraphicsPipelineKey has padding, which its hash, compare and save would read");

class GraphicsPipeline : public Pipeline {
public:
    struct SerializationSupport {
        VertexInputs<vk::VertexInputAttributeDescription> vertex_attributes{};
        VertexInputs<vk::VertexInputBindingDescription> vertex_bindings{};
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors{};
        vk::PipelineMultisampleStateCreateInfo multisampling{};
        std::vector<u32> tcs{};
        std::vector<u32> tes{};
        std::vector<u32> fragment{};
        /// psport: GetXfbStride, saved because a preloaded pipeline has no runtime infos.
        u32 xfb_stride{};
        /// psport: GetXfbSource. The creator sets it from the GS permutation it selected
        /// (PipelineSelection::xfb_source), since the stage Infos are shared by all permutations.
        std::optional<Shader::CopyShaderData::StreamOutBuffer> xfb_source{};

        void Serialize(Serialization::Archive& ar) const;
        bool Deserialize(Serialization::Archive& ar);
    };

    GraphicsPipeline(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
                     const Shader::Profile& profile, const GraphicsPipelineKey& key,
                     vk::PipelineCache pipeline_cache,
                     std::span<const Shader::Info*, MaxShaderStages> stages,
                     std::span<const Shader::RuntimeInfo, MaxShaderStages> runtime_infos,
                     std::optional<const Shader::Gcn::FetchShaderData> fetch_shader,
                     std::span<const vk::ShaderModule> modules, SerializationSupport& sdata,
                     bool preloading);
    ~GraphicsPipeline();

    const std::optional<const Shader::Gcn::FetchShaderData>& GetFetchShader() const noexcept {
        return fetch_shader;
    }

    const GraphicsPipelineKey& GetGraphicsKey() const {
        return key;
    }

    /// psport: the blend state the pipeline was created with, after translation (frame capture).
    const std::array<vk::PipelineColorBlendAttachmentState, AmdGpu::NUM_COLOR_BUFFERS>&
    BlendAttachments() const noexcept {
        return m_blend_attachments;
    }

    /// psport: stride in bytes of transform feedback buffer 0, which the GS captures its copy
    /// shader's stream-out into (vertex records in emission order, as the copy shader writes
    /// them); 0 when it captures nothing. Nonzero only while the draw's stream-out setup asks for
    /// exactly this capture (HwGeometryRuntimeInfo::xfb_stride); a stream-out GS that can't capture
    /// is never selected (PipelineCache::RefreshGraphicsStages).
    u32 GetXfbStride() const noexcept {
        return xfb_stride;
    }

    /// psport: where the GS permutation's copy shader loads stream-out buffer 0's V# from; set
    /// whenever GetXfbStride is nonzero.
    const std::optional<Shader::CopyShaderData::StreamOutBuffer>& GetXfbSource() const noexcept {
        return xfb_source;
    }

    /// Gets the attributes and bindings for vertex inputs.
    /// psport: `sharps`, when given, are the V#s of the fetch shader's attributes as the GPU
    /// command thread read them (in the draw packet): the V# tables they come from may have been
    /// rewritten by a later constant engine dump by the time the recording thread gets here.
    template <typename Attribute, typename Binding>
    void GetVertexInputs(VertexInputs<Attribute>& attributes, VertexInputs<Binding>& bindings,
                         VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
                         VertexInputs<AmdGpu::Buffer>& guest_buffers, u32 step_rate_0,
                         u32 step_rate_1, std::span<const AmdGpu::Buffer> sharps = {}) const;

private:
    void BuildDescSetLayout(bool preloading);

private:
    GraphicsPipelineKey key;
    std::optional<const Shader::Gcn::FetchShaderData> fetch_shader{};
    u32 xfb_stride{};
    std::optional<Shader::CopyShaderData::StreamOutBuffer> xfb_source{};
    std::array<vk::PipelineColorBlendAttachmentState, AmdGpu::NUM_COLOR_BUFFERS>
        m_blend_attachments{};
};

struct ClipDistanceShaderKey {
    std::array<std::tuple<u8, u8>, 8> clip_locations;

    bool operator==(const ClipDistanceShaderKey& key) const noexcept {
        return std::memcmp(this, &key, sizeof(key)) == 0;
    }
};

} // namespace Vulkan

template <>
struct std::hash<Vulkan::GraphicsPipelineKey> {
    std::size_t operator()(const Vulkan::GraphicsPipelineKey& key) const noexcept {
        return XXH3_64bits(&key, sizeof(key));
    }
};

template <>
struct std::hash<Vulkan::ClipDistanceShaderKey> {
    std::size_t operator()(const Vulkan::ClipDistanceShaderKey& key) const noexcept {
        return XXH3_64bits(&key, sizeof(key));
    }
};
