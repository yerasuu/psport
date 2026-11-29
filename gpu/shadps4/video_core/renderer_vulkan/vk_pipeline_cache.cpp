// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <ranges>
#include <string>
#include <thread>
#include <unordered_set>

#include "common/debug.h"
#include "common/hash.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/motion_history.h"
#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "psport_guest_memory.h"
#include "psport_settings.h"
#include "psport_threads.h"
#include "game_profile.h"
#include "psport_toggles.h"
#include "psport_native_probe.h"

namespace Vulkan {

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

constexpr static auto SpirvVersion1_6 = 0x00010600U;

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 512},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

// psport: the stream-out setups transform feedback reproduces: stream 0 alone, also the
// rasterized one, written to buffer 0 alone by an off-chip GS's copy shader. Vulkan captures one
// rasterization stream's outputs in emission order, which is the order the copy shader writes
// records in; other streams, several buffers and on-chip GS have no such one-to-one mapping.
static u32 StreamOutXfbStride(const AmdGpu::Regs& regs, const Instance& instance) {
    const auto& config = regs.vgt_strmout_config;
    if (!instance.IsTransformFeedbackSupported() || !config.streamout_0_en ||
        (config.raw & 0xe) != 0 || config.rast_stream != 0 || config.use_rast_stream_mask ||
        regs.vgt_strmout_buffer_config.stream_0_buf_en != 1 || regs.vgt_gs_mode.onchip != 0) {
        return 0;
    }
    const u32 stride = regs.vgt_strmout_buffers[0].vtx_stride * 4;
    // Every captured offset lies within the stride, so bounding it bounds all per-vertex limits.
    const auto& props = instance.GetTransformFeedbackProperties();
    if (stride == 0 || stride > props.maxTransformFeedbackBufferDataStride ||
        stride > props.maxTransformFeedbackBufferDataSize ||
        stride > props.maxTransformFeedbackStreamDataSize) {
        return 0;
    }
    return stride;
}

// Lowered user clip planes ride the same emulation path as guest-exported distances, so the
// fragment side arms whenever the hardware vertex stage lowers them, keeping its input locations
// in sync with the shifted vertex outputs.
static bool NeedsClipDistanceEmulation(const AmdGpu::Regs& regs, const Shader::Profile& profile) {
    const bool lowers_user_clip_planes =
        regs.clipper_control.user_clip_plane_enable &&
        !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
    return ((regs.vs_output_control.clip_distance_enable &&
             !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
            lowers_user_clip_planes) &&
           profile.needs_clip_distance_emulation;
}

const Shader::RuntimeInfo* PipelineCache::BuildRuntimeInfo(PipelineSelection& sel, HwStage stage,
                                                             SwStage l_stage) {
    auto& info = sel.runtime_infos[u32(l_stage)];
    const auto& regs = (*sel.regs);
    const auto BuildCommon = [&](const auto& program) {
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.dx10_clamp = program.settings.dx10_clamp;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = sel.infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    LOG_ERROR_COUNTED(Render_Vulkan,
                                      "Unknown tessellation topology {}, triangles assumed",
                                      static_cast<u32>(regs.tess_config.topology));
                    return AmdGpu::PrimitiveType::TriangleList;
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        if (!params_vc) {
            return nullptr;
        }
        info.hw.gs.vs_copy = params_vc->code;
        info.hw.gs.vs_copy_hash = params_vc->hash;
        info.hw.gs.xfb_stride = StreamOutXfbStride(regs, instance);
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        info.hw.vs.motion_location = sel.motion ? sel.motion_location : 0;
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.depth_before_shader = regs.depth_shader_control.depth_before_shader;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        info.hw.fs.motion_location = sel.motion ? sel.motion_location : 0;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const u32 sample_bits = (1u << (1u << regs.aa_config.msaa_num_samples)) - 1u;
        std::array<u16, 4> aa_mask;
        for (u32 pixel = 0; pixel < 4; ++pixel) {
            aa_mask[pixel] = regs.aa_mask.pixel[pixel] & sample_bits;
        }
        info.hw.fs.aa_mask_per_pixel =
            !std::ranges::all_of(aa_mask, [&](u16 mask) { return mask == aa_mask[0]; });
        info.hw.fs.aa_mask = info.hw.fs.aa_mask_per_pixel ? aa_mask : std::array<u16, 4>{};
        const auto mrt0_export_format = regs.color_export_format.GetFormat(0);
        const bool is_mrt0_alpha = mrt0_export_format >= AmdGpu::ShaderExportFormat::AR_32 &&
                                   mrt0_export_format <= AmdGpu::ShaderExportFormat::ABGR_32;
        const bool is_alpha_to_mask =
            regs.alpha_to_mask.enable && !regs.depth_shader_control.alpha_to_mask_disable;
        info.hw.fs.alpha_to_mask_enable =
            is_alpha_to_mask && is_mrt0_alpha &&
            (regs.color_shader_mask.GetMask(0) & AmdGpu::ColorBufferMask::ComponentA) != 0;
        if (is_alpha_to_mask && !info.hw.fs.alpha_to_mask_enable) {
            LOG_ERROR_COUNTED(Render_Vulkan,
                              "Alpha to mask with MRT0 exporting no alpha (export format {}, "
                              "CB_SHADER_MASK {:#x}), drawn without coverage",
                              u32(mrt0_export_format), regs.color_shader_mask.GetMask(0));
        }
        info.hw.fs.coverage_to_mask_enable = regs.depth_shader_control.coverage_to_mask_enable;
        const bool is_mask_from_shader =
            info.hw.fs.alpha_to_mask_enable || info.hw.fs.coverage_to_mask_enable;
        info.hw.fs.msaa_num_samples =
            is_mask_from_shader || regs.depth_shader_control.mask_export_enable
                ? regs.aa_config.msaa_num_samples
                : 0;
        info.hw.fs.mask_export_num_samples = regs.depth_shader_control.mask_export_enable
                                                 ? regs.depth_eqaa.mask_export_num_samples
                                                 : 0;
        info.hw.fs.alpha_to_mask_num_samples =
            is_mask_from_shader ? std::min<u32>(regs.depth_eqaa.alpha_to_mask_num_samples, 4) : 0;
        info.hw.fs.alpha_to_mask_eqaa_disable =
            is_mask_from_shader && regs.depth_eqaa.alpha_to_mask_eqaa_disable;
        u32 alpha_to_mask_offsets = 0;
        for (u32 pixel = 0; is_mask_from_shader && pixel < 4; ++pixel) {
            alpha_to_mask_offsets |= regs.alpha_to_mask.Offset(pixel) << (3 * pixel);
        }
        info.hw.fs.alpha_to_mask_offsets = alpha_to_mask_offsets;
        info.hw.fs.mrt0_export_format =
            is_mask_from_shader ? mrt0_export_format : AmdGpu::ShaderExportFormat::Zero;
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u8(ps_inputs[i].input_offset),
                .is_default = bool(ps_inputs[i].use_default),
                .is_flat = bool(ps_inputs[i].flat_shade),
                .default_value = u8(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = sel.graphics_key.color_buffers[i];
        }
        info.hw.fs.clip_distance_emulation = NeedsClipDistanceEmulation(regs, profile);
        break;
    }
    case HwStage::Compute: {
        const auto& cs_pgm = liverpool->GetCsRegs();
        info.props.num_user_data = cs_pgm.settings.num_user_regs;
        info.props.num_allocated_vgprs = cs_pgm.settings.num_vgprs * 4;
        info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
        info.props.dx10_clamp = cs_pgm.settings.dx10_clamp;
        info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                     cs_pgm.num_thread_z.full};
        info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                                  cs_pgm.IsTgidEnabled(2)};
        info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = sel.draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = sel.draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.is_indirect = sel.draw_indirect_params.is_indirect;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return &info;
}

// Complete before the constructor, since libc++ instantiates the members' deleters there (for
// the unwinding when it throws).
/// psport PS_ASYNC_PIPELINES: worker threads creating graphics pipelines (the driver's compile,
/// vkCreateGraphicsPipelines, with its own VkPipelineCache synchronization). Jobs run in order.
class PipelineCompiler {
public:
    explicit PipelineCompiler(u32 threads) {
        for (u32 i = 0; i < threads; ++i) {
            workers.emplace_back([this] { Run(); });
        }
    }
    ~PipelineCompiler() {
        {
            std::scoped_lock lk{mutex};
            stop = true;
        }
        cv.notify_all();
        for (auto& worker : workers) {
            worker.join();
        }
    }
    void Submit(std::function<void()> job) {
        {
            std::scoped_lock lk{mutex};
            jobs.push_back(std::move(job));
        }
        cv.notify_one();
    }

private:
    void Run() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lk{mutex};
                cv.wait(lk, [&] { return stop || !jobs.empty(); });
                if (jobs.empty()) {
                    return; // stopping, every job done
                }
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            job();
        }
    }
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::function<void()>> jobs;
    std::vector<std::thread> workers;
    bool stop = false;
};

struct PipelineCache::PendingPipeline {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    std::unique_ptr<GraphicsPipeline> pipeline;
    GraphicsPipeline::SerializationSupport sdata{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
};

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes} {
    sel.regs = &liverpool->regs;
    const auto& vk12_props = instance.GetVk12Properties();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .max_geometry_output_components = instance.MaxGeometryOutputComponents(),
        .max_geometry_total_output_components = instance.MaxGeometryTotalOutputComponents(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .supports_transform_feedback = instance_.IsTransformFeedbackSupported(),
        .supports_buffer_device_address = instance_.IsBufferDeviceAddressSupported(),
        .needs_manual_interpolation = instance.IsFragmentShaderBarycentricSupported() &&
                                      instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        // psport: older NVIDIA (Pascal) has no barycentrics; PS_INTERP_INT_FIX=0/1 overrides.
        .needs_integer_interpolation_fix = [&] {
            if (const char* env = std::getenv("PS_INTERP_INT_FIX")) {
                return env[0] == '1';
            }
            return !instance.IsFragmentShaderBarycentricSupported() &&
                   instance.GetDriverID() == vk::DriverId::eNvidiaProprietary;
        }(),
        // psport: by capability, not driver id; LDS ordering by subgroup barriers holds only when
        // the compute pipeline is guaranteed a 64-lane subgroup (requiredSubgroupSize 64).
        .needs_lds_barriers = !instance.IsSubgroupSize64Supported(),
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
        // psport PS_LAYER_MEMORY: buffers over nearly all memory go through the page table.
        .paged_buffers = VideoCore::BufferCache::LayerPagedActive(),
        // The game's buffer copy shader, from its profile (games/).
        .buffer_copy_shader_hash = Game::BufferCopyShader(),
        .scene_width = GetUpscalerPlacement().scene_width,
        .scene_height = GetUpscalerPlacement().scene_height,
    };
    // psport: the driver's cache is read before WarmUp, so the preload builds its pipelines
    // through it; it used to be made empty after the preload.
    if (EmulatorSettings.IsPipelineCacheEnabled()) {
        Storage::DataBase::Instance().Open();
    }
    pipeline_cache = std::make_unique<DriverPipelineCache>(instance);
    WarmUp();
}

PipelineCache::~PipelineCache() = default;

namespace {
// psport: shaders the recompiler could not translate and the draws and dispatches skipped for
// them, in the call summary.
u64 s_c_untranslated_shaders;
u64 s_c_untranslated_skips;

void ReportUntranslated(const Shader::Info& info, size_t perm_idx,
                        const Shader::TranslationError& error) {
    const u64 c_shaders = __atomic_add_fetch(&s_c_untranslated_shaders, 1, __ATOMIC_RELAXED);
    if (c_shaders == 1) {
        Common::Log::Stubbed("GPU shader not translated by the recompiler",
                             &s_c_untranslated_shaders);
    }
    LOG_ERROR(Render_Vulkan,
              "Shader {:#x}: not translated: {} ({} stage, permutation {}, {}:{}; {} so far), "
              "its draws and dispatches are skipped",
              info.pgm_hash, error.reason, info.hw_stage, perm_idx, error.sz_file, error.line,
              c_shaders);
}

void CountUntranslatedSkip() {
    if (__atomic_fetch_add(&s_c_untranslated_skips, 1, __ATOMIC_RELAXED) == 0) {
        Common::Log::Stubbed("GPU draw or dispatch skipped: shader not translated",
                             &s_c_untranslated_skips);
    }
}
} // namespace

// psport: shader/pipeline compile time on the GPU thread, reported by PS_FRAME_STATS.
std::atomic<u64> g_bb_compile_ns;
std::atomic<u32> g_bb_compiles;
namespace {
struct CompileTimer {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~CompileTimer() {
        g_bb_compile_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - start)
                                   .count());
        ++g_bb_compiles;
    }
};
} // namespace

namespace {
/// psport: a pipeline the driver rejected stays in the cache with a null handle (it is not
/// compiled again); its draws and dispatches are skipped.
template <typename T>
const T* UsablePipeline(const T* p_pipeline) {
    if (p_pipeline && !p_pipeline->Handle()) {
        LOG_ERROR_COUNTED(Render_Vulkan, "Draw or dispatch skipped: its pipeline was not created");
        return nullptr;
    }
    return p_pipeline;
}
} // namespace

bool PipelineCache::PrepareGraphicsPipeline(PipelineSelection& worker_sel) {
    // Tessellation stages read constant buffers from memory at selection time: not prepared.
    if (worker_sel.regs->stage_enable.hs_en) {
        return false;
    }
    return RefreshGraphicsKey(worker_sel) && !worker_sel.worker->failed;
}

const GraphicsPipeline* PipelineCache::TryPreparedPipeline(const PreparedDraw& prepared) {
    if (prepared.state.load(std::memory_order_acquire) != PreparedDraw::Ready ||
        prepared.reg_checksum != liverpool->gfx_reg_checksum) {
        return nullptr;
    }
    // Same registers; the stage programs and their flattened user data (which also covers
    // everything read from guest memory for the specialization) must match as well. This is
    // the per-stage work GetProgram does on the regular path.
    const auto& regs = liverpool->regs;
    for (u32 i = 0; i < prepared.c_stages; ++i) {
        const auto& stage = prepared.stages[i];
        const auto* pgm = regs.ProgramForStage(static_cast<u32>(stage.hw_stage));
        if (!pgm || !pgm->Address<u32*>()) {
            return nullptr;
        }
        const auto params = AmdGpu::GetParams(*pgm);
        if (!params || params->hash != stage.hash) {
            return nullptr;
        }
        auto& info = const_cast<Program*>(stage.p_program)->info;
        info.pgm_base = params->Base();
        info.user_data = params->user_data;
        info.RefreshFlatBuf();
        if (info.pgm_base != stage.pgm_base || info.flattened_ud_buf.size() != stage.c_flat ||
            std::memcmp(info.flattened_ud_buf.data(), stage.p_flat,
                        stage.c_flat * sizeof(u32)) != 0) {
            return nullptr;
        }
    }
    const auto it = graphics_pipelines.find(prepared.key);
    return it != graphics_pipelines.end() ? it->second.get() : nullptr;
}

namespace {
/// psport PS_ASYNC_PIPELINES: per render target (its address), how many frames in a row draws
/// went to it. Only the GPU thread (pipeline selection) touches it.
struct TargetStreak {
    u32 last_frame = ~0u;
    u32 frames = 0;
};
std::unordered_map<u64, TargetStreak> target_streaks;

/// The draw's render target: its first color buffer written, else its depth buffer, else 0.
u64 DrawTarget(const AmdGpu::Regs& regs) {
    if (regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Disable) {
        for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
            if (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) {
                return regs.color_buffers[cb].Address();
            }
        }
    }
    return regs.depth_buffer.DepthValid() ? regs.depth_buffer.DepthAddress() : 0;
}

/// Counts the frames in a row a target is drawn to (once per frame and target).
void NoteDrawTarget(const AmdGpu::Regs& regs) {
    static u64 last_target = 0;
    static u32 last_frame = ~0u;
    const u32 frame = PsStats::g_frame_number.load(std::memory_order_relaxed);
    const u64 target = DrawTarget(regs);
    if (target == 0 || (target == last_target && frame == last_frame)) {
        return;
    }
    last_target = target;
    last_frame = frame;
    auto& streak = target_streaks[target];
    if (streak.last_frame != frame) {
        streak.frames = streak.last_frame + 1 == frame ? streak.frames + 1 : 1;
        streak.last_frame = frame;
    }
}
} // namespace

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params,
                                                           const PreparedDraw* prepared,
                                                           bool indirect) {
    used_prepared = nullptr;
    if (PsNativeProbe::g_is_enabled) {
        PsNativeProbe::BeginSelection();
    }
    NoteDrawTarget(liverpool->regs);
    if (prepared) {
        if (const auto* pipeline = TryPreparedPipeline(*prepared)) {
            used_prepared = prepared;
            return UsablePipeline(pipeline);
        }
    }
    sel.draw_indirect_params = params;
    if (!RefreshGraphicsKey(sel)) {
        return nullptr;
    }
    if (const auto found = graphics_pipelines.find(sel.graphics_key); found != graphics_pipelines.end()) {
        return UsablePipeline(found->second.get());
    }
    if (PsNativeProbe::g_is_enabled) {
        PsNativeProbe::NotePipelineCompile();
    }
    // psport PS_ASYNC_PIPELINES: being compiled on a worker, or to be.
    const bool skippable = AsyncSkippable(sel, indirect);
    if (const auto pending = pending_graphics.find(sel.graphics_key); pending != pending_graphics.end()) {
        const std::shared_ptr<PendingPipeline> job = pending->second;
        {
            std::unique_lock lk{job->mutex};
            if (!job->done) {
                if (skippable) {
                    ++async_skipped;
                    return nullptr; // drawn from the frame its pipeline is ready
                }
                // A pass that is not drawn every frame needs it now: the wait is compile time.
                const auto start = std::chrono::steady_clock::now();
                job->cv.wait(lk, [&] { return job->done; });
                g_bb_compile_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - start)
                                           .count());
                ++async_waited;
            }
        }
        pending_graphics.erase(sel.graphics_key);
        return UsablePipeline(FinishPipeline(sel.graphics_key, *job));
    }
    if (skippable) {
        if (!compiler) {
            const char* env = std::getenv("PS_ASYNC_PIPELINE_THREADS");
            const u32 threads = env && *env ? u32(std::strtoul(env, nullptr, 10))
                                            : std::clamp(PsThreads::Available() / 4, 1u, 4u);
            compiler = std::make_unique<PipelineCompiler>(std::max(threads, 1u));
            std::printf("GPU: new pipelines of passes drawn every frame compile on %u threads "
                        "(%u hardware threads available; PS_ASYNC_PIPELINES=0: on the GPU thread, the game waits)\n",
                        std::max(threads, 1u), PsThreads::Available());
        }
        auto job = std::make_shared<PendingPipeline>();
        job->modules = sel.modules;
        pending_graphics.emplace(sel.graphics_key, job);
        ++async_started;
        ++g_bb_compiles;
        compiler->Submit([this, job, key = sel.graphics_key, infos = sel.infos,
                          runtime_infos = sel.runtime_infos, fetch = sel.fetch_shader,
                          modules = sel.modules, xfb_source = sel.xfb_source]() mutable {
            GraphicsPipeline::SerializationSupport sdata{.xfb_source = xfb_source};
            auto pipeline = std::make_unique<GraphicsPipeline>(
                instance, scheduler, desc_heap, profile, key, pipeline_cache->Handle(), infos,
                runtime_infos, fetch, modules, sdata, false);
            std::scoped_lock lk{job->mutex};
            job->pipeline = std::move(pipeline);
            job->sdata = std::move(sdata);
            job->done = true;
            job->cv.notify_all();
        });
        sel.fetch_shader.reset();
        return nullptr;
    }
    const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(sel.graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);
        CompileTimer timer;

        GraphicsPipeline::SerializationSupport sdata{.xfb_source = sel.xfb_source};
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, sel.graphics_key, pipeline_cache->Handle(),
            sel.infos, sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, false);

        RegisterPipelineData(sel.graphics_key, pipeline_hash, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (sel.infos[stage]) {
                    auto& m = sel.modules[stage];
                    module_related_pipelines[m].emplace_back(sel.graphics_key);
                }
            }
        }
        sel.fetch_shader.reset();
    }
    return UsablePipeline(it->second.get());
}

const GraphicsPipeline* PipelineCache::FinishPipeline(const GraphicsPipelineKey& key,
                                                      PendingPipeline& job) {
    const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(key);
    RegisterPipelineData(key, pipeline_hash, job.sdata);
    ++num_new_pipelines;
    if (EmulatorSettings.IsShaderCollect()) {
        for (const vk::ShaderModule module : job.modules) {
            if (module) {
                module_related_pipelines[module].emplace_back(key);
            }
        }
    }
    auto& slot = graphics_pipelines[key];
    slot = std::move(job.pipeline);
    return slot.get();
}

bool PipelineCache::AsyncSkippable(const PipelineSelection& selection, bool indirect) {
    // Only a pass drawn every frame may go without a draw for a frame or two (its render target
    // drawn to in each of the last frames, below). A one-time render compiles at once, as during
    // loading screens (a frame of fewer than 300 draws before this one). The pipeline must not
    // depend on the draw's vertex buffers (VK_EXT_vertex_input_dynamic_state). A size rule (the
    // scene's, the output's) missed most passes: many set a 16384 scissor.
    static const bool enabled = [] {
        const char* env = std::getenv("PS_ASYNC_PIPELINES");
        return !(env && env[0] == '0');
    }();
    if (!enabled || !instance.IsVertexInputDynamicState() || !selection.regs) {
        return false;
    }
    static u32 frame_seen = ~0u;
    static u64 draws_at_start = 0, last_frame_draws = 0;
    const u32 frame = PsStats::g_frame_number.load(std::memory_order_relaxed);
    const u64 draws = PsStats::g_c_draws.load(std::memory_order_relaxed);
    if (frame != frame_seen) {
        last_frame_draws = draws - draws_at_start;
        draws_at_start = draws;
        frame_seen = frame;
        static u32 printed = 0;
        const u32 second = PsStats::g_coarse_second.load(std::memory_order_relaxed);
        if (async_started != 0 && second - printed >= 5) {
            printed = second;
            std::printf("GPU: %llu pipelines compiled in the background, %llu draws went without "
                        "theirs meanwhile, %llu waited for one\n",
                        (unsigned long long)async_started, (unsigned long long)async_skipped,
                        (unsigned long long)async_waited);
            async_started = async_skipped = async_waited = 0;
        }
    }
    if (last_frame_draws < 300) {
        return false;
    }
    // A full-screen pass (one triangle or quad: lighting, fog, post-processing) waits for its
    // pipeline: going without one for a frame left whole frames grey. So does an indirect draw
    // (its size unknown here). What may go without is geometry, which shows a frame later.
    constexpr u32 FullScreenIndices = 12;
    if (indirect || selection.regs->num_indices <= FullScreenIndices) {
        return false;
    }
    // A pass drawn every frame: its render target drawn to in each of the last 8 frames (the
    // scene, the output, shadow maps, half-size and depth-only passes alike). A one-time render
    // (a face baked for a character, a texture made once) goes to a target new or used now and
    // then: compiled at once, as before.
    constexpr u32 PerFrameStreak = 8;
    const u64 target = DrawTarget(*selection.regs);
    const auto streak = target_streaks.find(target);
    return target != 0 && streak != target_streaks.end() && streak->second.frames >= PerFrameStreak;
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    if (!RefreshComputeKey()) {
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);
        CompileTimer timer;

        ComputePipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       pipeline_cache->Handle(), compute_key,
                                                       *sel.infos[0], sel.modules[0], sdata,
                                                       false);
        RegisterPipelineData(compute_key, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = sel.modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    }
    return UsablePipeline(it->second.get());
}

bool PipelineCache::RefreshGraphicsKey(PipelineSelection& sel) {
    std::memset(&sel.graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;

    const bool db_enabled = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();

    key.z_format = regs.depth_buffer.DepthValid() ? regs.depth_buffer.z_info.format
                                                  : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.sample_mask = 0;
    for (const u16 pixel_mask : regs.aa_mask.pixel) {
        key.sample_mask |= pixel_mask;
    }
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // Only potentially animated G-buffer draws may use the extra motion attachment. The
    // ordinary stage variant is needed first to inspect the vertex shader's resources.
    bool motion_possible = false;
    {
        u32 bound = 0;
        for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
            bound += (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) ? 1 : 0;
        }
        motion_possible = Shader::MotionVectors::positions_address != 0 && bound >= 5 &&
                          !regs.color_buffers[Shader::MotionVectors::Output] &&
                          regs.depth_buffer.DepthValid() &&
                          regs.depth_buffer.NumSamples() == 1 && !regs.IsClipDisabled() &&
                          regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs;
        // One location more than the parameters in case clip distances are emulated, which shifts
        // them all by one.
        u32 num_params = regs.vs_output_config.NumExports();
        for (u32 i = 0; i < regs.num_interp; ++i) {
            if (!regs.ps_inputs[i].use_default) {
                num_params = std::max<u32>(num_params, regs.ps_inputs[i].input_offset + 1);
            }
        }
        sel.motion_location = u8(num_params + 1);
        motion_possible &= sel.motion_location <= Shader::MotionVectors::MaxLocation;
    }
    sel.motion = false;

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf ||
            !(regs.color_target_mask.GetMask(cb) & regs.color_shader_mask.GetMask(cb))) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        // Fill color target information
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = col_buf.GetDataFmt();
        color_buffer.num_format = col_buf.GetNumberFmt();
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();

        const auto& bc = regs.blend_control[cb];
        color_buffer.blend_self_scale =
            bc.enable && !col_buf.info.blend_bypass &&
            (bc.color_func == AmdGpu::BlendControl::BlendFunc::Min ||
             bc.color_func == AmdGpu::BlendControl::BlendFunc::Max) &&
            bc.color_src_factor == AmdGpu::BlendControl::BlendFactor::SrcColor &&
            bc.color_dst_factor == AmdGpu::BlendControl::BlendFactor::DstColor;
    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages(sel)) {
        return false;
    }
    if (motion_possible) {
        const auto* vs = sel.infos[static_cast<u32>(Shader::SwStage::Vertex)];
        if (vs) {
            // Shaders with a bone palette (motion_history.h). Small skeletons (weapons,
            // props) also include static world pieces: the rasterizer gives those
            // history only while their constants change.
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                if (buffer.Valid() && buffer.GetStride() == 16 &&
                    Motion::ClassifyBuffer(buffer.GetSize(), GetUpscalerPlacement()) !=
                        Motion::BufferRole::Other) {
                    sel.motion = true;
                    break;
                }
            }
        }
        // PS_MOTION_SELECT_LOG=1: each G-buffer vertex shader once, with its buffer sizes
        // and the selection, to find animated models that the size rule leaves out.
        static const bool select_log = [] {
            const char* value = std::getenv("PS_MOTION_SELECT_LOG");
            return value && value[0] == '1';
        }();
        if (select_log && vs) {
            std::string sizes;
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                sizes += fmt::format(" {}/{}", buffer.GetSize(), buffer.GetStride());
            }
            static std::mutex log_mutex;
            static std::unordered_set<u64> logged;
            std::scoped_lock lock{log_mutex};
            if (logged.insert(vs->pgm_hash ^ std::hash<std::string>{}(sizes)).second) {
                std::printf("Motion select: vs %016llx %s, buffers (size/stride):%s\n",
                            static_cast<unsigned long long>(vs->pgm_hash),
                            sel.motion ? "ON " : "off", sizes.c_str());
            }
        }
        // Keep the old broad path available for visual A/B tests.
        static const bool all_motion = [] {
            const char* value = std::getenv("PS_OBJECT_MOTION_ALL");
            return value && value[0] == '1';
        }();
        if (all_motion) {
            sel.motion = true;
        }
        if (sel.motion && !RefreshGraphicsStages(sel)) {
            return false;
        }
    }

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask =
            regs.color_target_mask.GetMask(cb) & regs.color_shader_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] =
            vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

    if (sel.motion) {
        constexpr u32 mv = Shader::MotionVectors::Output;
        key.motion_vectors = 1;
        key.mrt_mask |= 1u << mv;
        // Slots between the shader's targets and the motion target get no view when rendering,
        // so their formats must be undefined too, even where the registers bind a buffer.
        for (u32 cb = key.num_color_attachments; cb < mv; ++cb) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
        }
        key.num_color_attachments = mv + 1;
        auto& color_buffer = key.color_buffers[mv];
        color_buffer.data_format = AmdGpu::DataFormat::Format32_32_32_32;
        color_buffer.num_format = AmdGpu::NumberFormat::Float;
        color_buffer.swizzle = AmdGpu::IdentityMapping;
        key.write_masks[mv] = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        key.color_samples[mv] = 1;
    }

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

// psport: which geometry-shader setups the translator still skips, and how often. Each distinct
// setup (stream-out streams and buffers, on-chip mode, GS program) is described once; the skipped
// draws are counted, every 5000 reported. What to implement first is read off this. Stream-out
// that transform feedback reproduces (StreamOutXfbStride) goes through.
static bool SkipUnsupportedGeometry(const AmdGpu::Regs& regs, const Instance& instance, const char* stages) {
    const bool onchip = regs.vgt_gs_mode.onchip != 0;
    const u32 strmout = regs.vgt_strmout_config.raw;
    if ((!onchip && !strmout) || StreamOutXfbStride(regs, instance) != 0) {
        return false;
    }
    static std::mutex lock;
    static std::unordered_set<u64> described;
    static u64 skipped_streamout, skipped_onchip;
    const auto* gs = regs.ProgramForStage(static_cast<u32>(HwStage::Geometry));
    const u64 gs_address = gs ? reinterpret_cast<u64>(gs->Address<u32*>()) : 0;
    const u32 buffers = *reinterpret_cast<const u32*>(&regs.vgt_strmout_buffer_config);
    const u64 key = gs_address ^ (u64(strmout) << 48) ^ (u64(buffers) << 32) ^ (onchip ? 1ull << 63 : 0);
    std::scoped_lock guard{lock};
    (strmout ? skipped_streamout : skipped_onchip)++;
    if (described.insert(key).second) {
        // PS_DUMP_SKIPPED_GS=<dir>: the GS and its copy shader (the VS stage), up to s_endpgm, to
        // disassemble what a stream-out implementation has to reproduce.
        if (const char* dir = std::getenv("PS_DUMP_SKIPPED_GS")) {
            for (const auto [stage, label] : {std::pair{HwStage::Geometry, "gs"}, std::pair{HwStage::Vertex, "copy"},
                                              std::pair{HwStage::Export, "es"}}) {
                const auto* program = regs.ProgramForStage(static_cast<u32>(stage));
                const u32* code = program ? program->Address<u32*>() : nullptr;
                if (!code) {
                    continue;
                }
                size_t words = 0;
                while (words < 16384 && code[words] != 0xBF810000u) {
                    ++words;
                }
                const std::string path = std::format("{}/{}_{:x}.bin", dir, label, reinterpret_cast<u64>(code));
                if (FILE* f = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(code, 4, words + 1, f);
                    std::fclose(f);
                }
            }
        }
        std::string buffer_regs;
        const u32 buffer_mask = (buffers | buffers >> 4 | buffers >> 8 | buffers >> 12) & 0xf;
        for (u32 i = 0; i < 4; ++i) {
            if (buffer_mask >> i & 1) {
                const auto& buffer = regs.vgt_strmout_buffers[i];
                buffer_regs += std::format(", buffer {} size/stride/offset {:#x}/{}/{:#x} dwords", i, buffer.size,
                                           static_cast<u32>(buffer.vtx_stride), buffer.offset);
            }
        }
        const auto& vs = regs.vs_program.settings;
        LOG_WARNING(Render_Vulkan,
                    "Skipped {} draw: {}{}stream-out config {:#x} (streams {:04b}, rasterized {}), "
                    "buffers {:#06x}{}, copy VS so_en {} so_base_en {:04b} user SGPRs {}, GS program {:#x}",
                    stages, onchip ? "on-chip GS, " : "", strmout ? "" : "no ", strmout, strmout & 0xf,
                    static_cast<u32>(regs.vgt_strmout_config.rast_stream), buffers, buffer_regs,
                    static_cast<u32>(vs.so_en), static_cast<u32>(vs.so_base_en), static_cast<u32>(vs.num_user_regs),
                    gs_address);
    }
    if ((skipped_streamout + skipped_onchip) % 5000 == 0) {
        LOG_WARNING(Render_Vulkan, "Skipped geometry-shader draws so far: {} with stream-out, {} on-chip only",
                    skipped_streamout, skipped_onchip);
    }
    return true;
}

bool PipelineCache::RefreshGraphicsStages(PipelineSelection& sel) {
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;
    sel.fetch_shader = std::nullopt;
    sel.xfb_source.reset();

    Shader::Backend::Bindings binding{};
    u32 bound_xfb_stride{};
    bool has_untranslated_stage = false;
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto params = AmdGpu::GetParams(*pgm);
        std::optional<Shader::Gcn::FetchShaderData> fetch_shader_;
        if (params) {
            std::tie(sel.infos[stage_out_idx], sel.modules[stage_out_idx], fetch_shader_,
                     key.stage_hashes[stage_out_idx], bound_xfb_stride, sel.xfb_source) =
                GetProgram(sel, stage_in, stage_out, *params, binding);
        } else {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            sel.modules[stage_out_idx] = nullptr;
        }
        if (!sel.modules[stage_out_idx]) {
            if (!has_untranslated_stage && !sel.worker) {
                CountUntranslatedSkip();
            }
            has_untranslated_stage = true;
            return false;
        }
        if (fetch_shader_) {
            sel.fetch_shader = fetch_shader_;
        }
        return true;
    };

    // psport: a stream-out GS whose module came out without transform feedback (the copy
    // shader's stores didn't map onto it) must not draw: the vertices later draws read back would
    // not be written. The emitter logs why. Called right after the GS is bound, so
    // bound_xfb_stride is that permutation's.
    const auto loses_stream_out = [&] {
        const u32 stride = sel.runtime_infos[u32(SwStage::Geometry)].hw.gs.xfb_stride;
        return stride != 0 && bound_xfb_stride != stride;
    };

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    if (!bind_stage(HwStage::Fragment, SwStage::Fragment)) {
        // psport: no pixel shader, but the clip distance discard shader may still be needed,
        // decided from this draw's registers and not from a previous draw's fragment stage.
        auto& fs_runtime = sel.runtime_infos[u32(SwStage::Fragment)];
        fs_runtime.Initialize(HwStage::Fragment, SwStage::Fragment);
        fs_runtime.hw.fs.clip_distance_emulation = NeedsClipDistanceEmulation(regs, profile);
    }

    const auto* fs_info = sel.infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (SkipUnsupportedGeometry(regs, instance, "ES-GS")) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry) || loses_stream_out()) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (SkipUnsupportedGeometry(regs, instance, "LS-HS-ES-GS")) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry) || loses_stream_out()) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }
    if (has_untranslated_stage) {
        return false;
    }

    const auto* vs_info = sel.infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && sel.fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        u32 vertex_binding = 0;
        for (const auto& attrib : sel.fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            if (vertex_binding >= MaxVertexBufferCount) {
                LOG_ERROR_COUNTED(Render_Vulkan,
                                  "Draw with more than {} vertex attributes skipped (no vertex "
                                  "input dynamic state)",
                                  MaxVertexBufferCount);
                return false;
            }
            key.vertex_buffer_formats[vertex_binding++] =
                Vulkan::LiverpoolToVK::VertexInputFormat(buffer);
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto cs_params = AmdGpu::GetParams(cs_pgm);
    if (!cs_params) {
        CountUntranslatedSkip();
        return false;
    }
    std::tie(sel.infos[0], sel.modules[0], sel.fetch_shader, compute_key.value, std::ignore,
             std::ignore) =
        GetProgram(sel, HwStage::Compute, SwStage::Compute, *cs_params, binding);
    if (!sel.modules[0]) {
        CountUntranslatedSkip();
        return false;
    }
    return true;
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
    ZoneScopedNC("Shader compile", RendererMarkerColor);
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");
    CompileTimer timer;

    const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
    if (!ir_program) {
        ReportUntranslated(info, perm_idx, ir_program.error());
        return {};
    }
    auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, *ir_program, binding);
    if (!spv) {
        ReportUntranslated(info, perm_idx, spv.error());
        return {};
    }
    DumpShader(*spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");

    vk::ShaderModule module;

    auto patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
    const bool is_patched = patch && EmulatorSettings.IsPatchShaders();
    if (is_patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        module = CompileSPV(*patch, instance.GetDevice());
    } else {
        module = CompileSPV(*spv, instance.GetDevice());
    }

    RegisterShaderBinary(std::move(*spv), info.pgm_hash, perm_idx);

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Vulkan::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, *spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }
    return module;
}

namespace {
/// psport: the values a StageSpecialization of a program, whose Info is fixed once translated,
/// derives from its sharps and start bindings, word for word as it stores them: equal words with
/// an equal RuntimeInfo (compared apart, by its operator==) mean an equal specialization. Sharp
/// base addresses and the user data words holding them change per draw without changing what is
/// derived, so only the derived fields go in. The fetch shader goes in as its code, because equal
/// code parses the same; `fetch` must be the parse of the fetch shader the key is compared against.
/// False when the inputs cannot all be read here: tessellation stages also read a constant buffer
/// from guest memory, and a fetch shader that did not parse has no known code length.
bool BuildSpecKey(const Shader::Info& info, const Shader::Profile& profile,
                  const Shader::Backend::Bindings& start,
                  const std::optional<Shader::Gcn::FetchShaderData>& fetch,
                  std::vector<u32>& out_key) {
    static_assert(sizeof(AmdGpu::CompMapping) == sizeof(u32));
    if (info.sw_stage == SwStage::TessellationControl ||
        info.sw_stage == SwStage::TessellationEval || (info.has_fetch_shader && !fetch)) {
        return false;
    }
    out_key.clear();
    const auto push_mapping = [&out_key](const AmdGpu::CompMapping& mapping) {
        out_key.push_back(std::bit_cast<u32>(mapping.array));
    };
    if (info.has_fetch_shader) {
        const u32* p_code = Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base);
        const size_t c_words = (fetch->size + sizeof(u32) - 1) / sizeof(u32);
        out_key.push_back(fetch->size);
        out_key.insert(out_key.end(), p_code, p_code + c_words);
        if (info.sw_stage == SwStage::Vertex) {
            for (const auto& attribute : fetch->attributes) {
                const auto sharp = attribute.GetSharp(info);
                if (!sharp) {
                    out_key.push_back(0);
                    continue;
                }
                out_key.push_back(1 | u32(AmdGpu::GetNumberClass(sharp.GetNumberFmt())) << 1 |
                                  u32(sharp.data_format) << 8);
                push_mapping(sharp.DstSelect());
            }
        }
    }
    bool has_bound = false;
    for (const auto& desc : info.buffers) {
        const auto sharp = desc.GetSharp(info);
        if (!sharp) {
            out_key.push_back(0);
            continue;
        }
        has_bound = true;
        const bool is_paged = Shader::IsPagedBuffer(profile.paged_buffers, sharp);
        out_key.push_back(1 | u32(is_paged) << 1 | u32(sharp.swizzle_enable) << 2);
        out_key.push_back(sharp.GetStride());
        if (desc.is_formatted) {
            out_key.push_back(u32(sharp.data_format) | u32(sharp.GetNumberFmt()) << 8);
            push_mapping(sharp.DstSelect());
            out_key.push_back(u32(sharp.GetNumberConversion()));
        }
        if (sharp.swizzle_enable) {
            out_key.push_back(u32(sharp.index_stride) | u32(sharp.element_size) << 8);
        }
    }
    for (const auto& desc : info.images) {
        const auto sharp = desc.GetSharp(info);
        if (!sharp) {
            out_key.push_back(0);
            continue;
        }
        has_bound = true;
        const auto num_fmt = sharp.GetNumberFmt();
        const bool is_srgb = !desc.is_written && num_fmt == AmdGpu::NumberFormat::Srgb;
        out_key.push_back(1 | u32(AmdGpu::IsInteger(num_fmt)) << 1 | u32(sharp.IsCube()) << 2 |
                          u32(is_srgb) << 3 | u32(sharp.GetViewType(desc.is_array)) << 8);
        if (desc.is_written) {
            out_key.push_back(u32(sharp.data_format));
            push_mapping(sharp.DstSelect());
        }
        out_key.push_back(u32(sharp.GetNumberConversion()));
        out_key.push_back(desc.NumBindings(info));
    }
    for (const auto& desc : info.fmasks) {
        const auto sharp = desc.GetSharp(info);
        if (!sharp) {
            out_key.push_back(0);
            continue;
        }
        has_bound = true;
        out_key.push_back(1);
        out_key.push_back(u32(sharp.width));
        out_key.push_back(u32(sharp.height));
    }
    for (const auto& desc : info.samplers) {
        const auto sharp = desc.GetSharp(info);
        out_key.push_back(sharp ? 1 | u32(sharp.force_unnormalized) << 1 |
                                      u32(sharp.force_degamma) << 2
                                : 0);
    }
    // StageSpecialization compares start bindings only when some buffer, image or fmask is bound.
    if (has_bound) {
        out_key.push_back(start.unified);
        out_key.push_back(start.buffer);
        out_key.push_back(start.user_data);
    }
    return true;
}

void SetXfbCapture(Shader::StageSpecialization& spec, const Shader::Info& translated) {
    spec.xfb_stride = translated.xfb_stride;
    const auto& buffers = translated.gs_copy_data.stream_out_buffers;
    if (translated.xfb_stride != 0 && !buffers.empty()) {
        spec.xfb_source = buffers[0];
    }
}

/// A GS program used with copy shaders whose stream-out layouts differ: before stream-out was
/// captured per permutation, the later ones captured with the first one's buffer source.
void NoteStreamOutLayout(const Shader::Info& program_info, const Shader::Info& translated,
                         size_t perm_idx) {
    const auto& first = program_info.gs_copy_data;
    const auto& copy = translated.gs_copy_data;
    if (translated.sw_stage != SwStage::Geometry ||
        (first.stream_out_parsed == copy.stream_out_parsed &&
         first.stream_out_buffers == copy.stream_out_buffers &&
         first.stream_out_stores == copy.stream_out_stores)) {
        return;
    }
    static std::unordered_set<u64> s_noted;
    if (s_noted.insert(translated.pgm_hash).second) {
        LOG_WARNING(Render_Vulkan,
                    "GS {:#x} permutation {} has a copy shader whose stream-out layout differs "
                    "from the program's first ({} stores, {} buffers against {}, {}): captured "
                    "per permutation ({} GS programs so far)",
                    translated.pgm_hash, perm_idx, copy.stream_out_stores.size(),
                    copy.stream_out_buffers.size(), first.stream_out_stores.size(),
                    first.stream_out_buffers.size(), s_noted.size());
    }
}
} // namespace

PipelineCache::Result PipelineCache::GetProgram(PipelineSelection& sel, HwStage hw_stage,
                                                SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding) {
    const auto* p_built_info = BuildRuntimeInfo(sel, hw_stage, sw_stage);
    if (!p_built_info) {
        if (sel.worker) {
            sel.worker->failed = true;
        }
        return {};
    }
    auto runtime_info = *p_built_info;
    if (sel.worker) {
        // psport: draw-preparation worker: look up only, with the worker's own Info copy.
        auto& worker = *sel.worker;
        std::shared_lock lk{programs_mutex};
        const auto found_program = program_cache.find(params.hash);
        if (found_program == program_cache.end() || !found_program->second->info_template) {
            worker.failed = true;
            return {};
        }
        const Program* program = found_program->second.get();
        auto [it_info, new_info] = worker.infos.try_emplace(program, *program->info_template);
        auto& info = it_info->second;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        // The walk of resource tables and the fetch shader parse read guest memory through
        // pointers in the registers; ahead of the GPU thread that memory may already be reused. A
        // fault returns here (g_p_runtime_fault_recover) and the draw is left to the GPU thread. A
        // jump out of the specialization leaks its partial allocations (rare).
        PsHostRecoveryPoint recover;
        if (PS_HOST_RECOVERY_SET(recover)) {
            worker.failed = true;
            return {};
        }
        g_p_runtime_fault_recover = &recover;
        info.RefreshFlatBuf();
        auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);
        g_p_runtime_fault_recover = nullptr;
        const auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
        if (it == program->modules.end()) {
            worker.failed = true;
            return {};
        }
        info.AddBindings(binding);
        const size_t perm_idx = std::distance(program->modules.begin(), it);
        worker.stages.push_back(
            {program, params.hash, hw_stage, info.pgm_base, &info.flattened_ud_buf});
        return std::make_tuple(&info, it->module, it->spec.fetch_shader_data,
                               HashCombine(params.hash, perm_idx), it->spec.xfb_stride,
                               it->spec.xfb_source);
    }

    auto it_pgm = program_cache.find(params.hash); // this thread is the only writer
    if (it_pgm == program_cache.end()) {
        if (m_untranslated_programs.contains(params.hash)) {
            return {};
        }
        auto new_program = std::make_unique<Program>(hw_stage, sw_stage, params);
        auto start = binding;
        const auto module =
            CompileModule(new_program->info, runtime_info, params.code, 0, binding);
        if (!module) {
            m_untranslated_programs.insert(params.hash);
            return {};
        }
        auto spec = Shader::StageSpecialization(new_program->info, runtime_info, profile, start);
        SetXfbCapture(spec, new_program->info);
        const auto perm_hash = HashCombine(params.hash, 0);

        RegisterShaderMeta(new_program->info, spec.fetch_shader_data, spec, perm_hash, 0);
        new_program->AddPermut(module, std::move(spec));
        new_program->info_template = std::make_unique<Shader::Info>(new_program->info);
        Program* program = new_program.get();
        {
            std::unique_lock lk{programs_mutex};
            program_cache.emplace(params.hash, std::move(new_program));
        }
        return std::make_tuple(&program->info, module, program->modules[0].spec.fetch_shader_data,
                               perm_hash, program->modules[0].spec.xfb_stride,
                               program->modules[0].spec.xfb_source);
    }

    auto& program = it_pgm.value();
    if (!program->info_template) {
        // Programs loaded by the pipeline cache warm-up get their template on first use.
        std::unique_lock lk{programs_mutex};
        program->info_template = std::make_unique<Shader::Info>(program->info);
    }
    auto& info = program->info;
    info.pgm_base = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.user_data = params.user_data;
    info.RefreshFlatBuf();
    if (program->last_used < program->modules.size() && !program->last_used_key.empty() &&
        runtime_info == program->last_used_runtime &&
        BuildSpecKey(info, profile, binding, program->last_used_fetch, m_spec_key) &&
        m_spec_key == program->last_used_key) {
        PsStats::g_c_spec_key_hits.fetch_add(1, std::memory_order_relaxed);
        info.AddBindings(binding);
        const auto& used = program->modules[program->last_used];
        return std::make_tuple(&program->info, used.module, used.spec.fetch_shader_data,
                               HashCombine(params.hash, program->last_used),
                               used.spec.xfb_stride, used.spec.xfb_source);
    }
    PsStats::g_c_spec_builds.fetch_add(1, std::memory_order_relaxed);
    auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};

    // psport: consecutive draws of a program almost always use the same permutation.
    auto it = program->last_used < program->modules.size() &&
                      program->modules[program->last_used].spec == spec
                  ? program->modules.begin() + program->last_used
                  : std::ranges::find(program->modules, spec, &Program::Module::spec);
    if (it != program->modules.end()) {
        program->last_used = std::distance(program->modules.begin(), it);
        if (BuildSpecKey(info, profile, binding, spec.fetch_shader_data, program->last_used_key)) {
            program->last_used_runtime = runtime_info;
            program->last_used_fetch = spec.fetch_shader_data;
        } else {
            program->last_used_key.clear();
        }
    }
    if (it == program->modules.end()) {
        if (std::ranges::find(program->untranslated_specs, spec) !=
            program->untranslated_specs.end()) {
            return {};
        }
        auto new_info = Shader::Info(hw_stage, sw_stage, params);
        module = CompileModule(new_info, runtime_info, params.code, perm_idx, binding);
        if (!module) {
            program->untranslated_specs.push_back(std::move(spec));
            return {};
        }
        SetXfbCapture(spec, new_info);
        NoteStreamOutLayout(info, new_info, perm_idx);

        RegisterShaderMeta(info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        std::unique_lock lk{programs_mutex};
        program->AddPermut(module, std::move(spec));
    } else {
        info.AddBindings(binding);
        module = it->module;
        perm_idx = std::distance(program->modules.begin(), it);
        perm_hash = HashCombine(params.hash, perm_idx);
    }
    return std::make_tuple(&program->info, module,
                           program->modules[perm_idx].spec.fetch_shader_data, perm_hash,
                           program->modules[perm_idx].spec.xfb_stride,
                           program->modules[perm_idx].spec.xfb_source);
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    std::optional<vk::ShaderModule> new_module{};
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                graphics_pipelines.erase(graphics_key);
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    if (const auto c_read = file.Read(code); c_read != code.size()) {
        LOG_ERROR_COUNTED(Render_Vulkan, "Shader patch {} read short ({} of {} words), not applied",
                          filepath.string(), c_read, code.size());
        return {};
    }
    return code;
}
} // namespace Vulkan
