// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <vector>
#include <chrono>
#include <cstdio>
#include <time.h>
#ifndef _WIN32
#include <sys/resource.h>
#endif
#include <cstring>
#include <dirent.h>
#include <x86intrin.h>
#include <unistd.h>
#include "common/assert.h"
#include "psport_settings.h"
#include "psport_toggles.h"
#include "psport_native_probe.h"
#include "game_profile.h"
#include "psport_wait_trace.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "common/debug.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/videoout/driver.h"
#include "core/libraries/kernel/equeue.h"

extern "C" void runtime_sleep_stats(uint64_t* calls, uint64_t* ns);
extern "C" void runtime_wait_report(double frames);
#include "video_core/page_manager.h"
#include "core/libraries/videoout/videoout_error.h"
#include "imgui/renderer/imgui_core.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_breadcrumbs.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

extern std::unique_ptr<Vulkan::Presenter> presenter;
extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Vulkan {
extern std::atomic<u64> g_bb_compile_ns;
extern std::atomic<u32> g_bb_compiles;
} // namespace Vulkan

namespace Libraries::VideoOut {

constexpr static bool Is32BppPixelFormat(PixelFormat format) {
    switch (format) {
    case PixelFormat::A8R8G8B8Srgb:
    case PixelFormat::A8B8G8R8Srgb:
    case PixelFormat::A2R10G10B10:
    case PixelFormat::A2R10G10B10Srgb:
    case PixelFormat::A2R10G10B10Bt2020Pq:
        return true;
    default:
        return false;
    }
}

constexpr u32 PixelFormatBpp(PixelFormat pixel_format) {
    switch (pixel_format) {
    case PixelFormat::A16R16G16B16Float:
        return 8;
    default:
        return 4;
    }
}

VideoOutDriver::VideoOutDriver(u32 width, u32 height) {
    main_port.resolution.full_width = width;
    main_port.resolution.full_height = height;
    main_port.resolution.pane_width = width;
    main_port.resolution.pane_height = height;
    const char* separate = std::getenv("PS_PRESENT_THREAD");
    separate_swap = !(separate && separate[0] == '0');
    if (separate_swap) {
        swap_thread = std::jthread([&](std::stop_token token) { SwapThread(token); });
    }
    present_thread = std::jthread([&](std::stop_token token) { PresentThread(token); });
}

void VideoOutDriver::RunPresenter(std::function<void()> work, bool if_idle) {
    if (!separate_swap) {
        work();
        return;
    }
    {
        std::scoped_lock lock{swap_mutex};
        if (if_idle && (swap_busy || !swap_queue.empty())) {
            return; // a redraw of the last frame is pointless while frames are queued
        }
        swap_queue.push_back(std::move(work));
    }
    swap_cv.notify_one();
}

void VideoOutDriver::SwapThread(std::stop_token token) {
    Common::SetCurrentThreadName("psport:Present");
    while (true) {
        std::function<void()> work;
        {
            std::unique_lock lock{swap_mutex};
            swap_busy = false;
            if (!swap_cv.wait(lock, token, [this] { return !swap_queue.empty(); })) {
                return;
            }
            work = std::move(swap_queue.front());
            swap_queue.pop_front();
            swap_busy = true;
        }
        ZoneScopedNC("Swap", RendererMarkerColor);
        work();
    }
}

VideoOutDriver::~VideoOutDriver() = default;

int VideoOutDriver::Open(const ServiceThreadParams* params) {
    if (main_port.is_open) {
        return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
    }
    main_port.is_open = true;
    liverpool->SetVoPort(&main_port);
    return 1;
}

void VideoOutDriver::Close(s32 handle) {
    std::scoped_lock lock{mutex};

    // Mark as closed
    main_port.is_open = false;
    main_port.flip_rate = 0;
    main_port.prev_index = -1;

    // Clear port information
    std::memset(main_port.buffer_labels.data(), 0, sizeof(main_port.buffer_labels));
    std::memset(main_port.groups.data(), 0, sizeof(main_port.groups));
    std::memset(&main_port.vblank_status, 0, sizeof(main_port.vblank_status));
    main_port.flip_status = FlipStatus{};

    // Re-initialize buffers
    std::memset(main_port.buffer_slots.data(), 0, sizeof(main_port.buffer_slots));
    for (auto& buffer : main_port.buffer_slots) {
        buffer.group_index = -1;
    }

    // Clear events
    {
        std::scoped_lock events_lock{main_port.port_mutex};
        for (auto event : main_port.flip_events) {
            auto equeue = Kernel::GetEqueue(event);
            if (equeue != nullptr) {
                equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                                    Kernel::OrbisKernelEvent::Filter::VideoOut);
            }
        }
        main_port.flip_events.clear();
    }
    std::scoped_lock events_lock{main_port.vo_mutex};
    for (auto event : main_port.vblank_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.vblank_events.clear();
}

VideoOutPort* VideoOutDriver::GetPort(int handle) {
    if (handle != 1) [[unlikely]] {
        return nullptr;
    }
    return &main_port;
}

// psport: the options libSceVideoOut accepts (kb #1768): the low three bits clear or all set (VR),
// strict colorimetry, and 0x10 only on a port that supports it, which none here does.
static bool IsBufferOptionValid(u32 option) {
    const u32 stereo = option & SCE_VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_VR;
    const u32 others = option & ~u32(SCE_VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_VR |
                                     SCE_VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_STRICT_COLORIMETRY);
    if ((stereo != 0 && stereo != SCE_VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_VR) || others != 0) {
        LOG_ERROR_COUNTED(Lib_VideoOut, "Buffer attribute option {:#x} not accepted", option);
        return false;
    }
    return true;
}

int VideoOutDriver::RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses,
                                    s32 bufferNum, const BufferAttribute* attribute) {
    const s32 group_index = port->FindFreeGroup();
    if (group_index >= MaxDisplayBufferGroups) {
        return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    }

    if (startIndex + bufferNum > MaxDisplayBuffers || startIndex > MaxDisplayBuffers ||
        bufferNum > MaxDisplayBuffers) {
        LOG_ERROR(Lib_VideoOut,
                  "Attempted to register too many buffers startIndex = {}, bufferNum = {}",
                  startIndex, bufferNum);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    const s32 end_index = startIndex + bufferNum;
    if (bufferNum > 0 &&
        std::any_of(port->buffer_slots.begin() + startIndex, port->buffer_slots.begin() + end_index,
                    [](auto& buffer) { return buffer.group_index != -1; })) {
        return ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (!IsBufferOptionValid(attribute->option)) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_OPTION;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "startIndex = {}, bufferNum = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             startIndex, bufferNum, GetPixelFormatString(attribute->pixel_format),
             attribute->aspect_ratio, static_cast<u32>(attribute->tiling_mode), attribute->width,
             attribute->height, attribute->pitch_in_pixel, attribute->option);

    auto& group = port->groups[group_index];
    std::memcpy(&group.attrib, attribute, sizeof(BufferAttribute));
    group.is_occupied = true;

    for (u32 i = 0; i < bufferNum; i++) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(addresses[i]);
        port->buffer_slots[startIndex + i] = VideoOutBuffer{
            .group_index = group_index,
            .address_left = address,
            .address_right = 0,
        };
        Vulkan::FrameCapture::AddDisplayBuffer(address);

        // Reset flip label also when registering buffer
        port->buffer_labels[startIndex + i] = 0;
        port->SignalVoLabel();

        presenter->RegisterVideoOutSurface(group, address);
        LOG_INFO(Lib_VideoOut, "buffers[{}] = {:#x}", i + startIndex, address);
    }

    return group_index;
}

int VideoOutDriver::UnregisterBuffers(VideoOutPort* port, s32 attributeIndex) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    auto& group = port->groups[attributeIndex];
    group.is_occupied = false;

    for (auto& buffer : port->buffer_slots) {
        if (buffer.group_index != attributeIndex) {
            continue;
        }
        buffer.group_index = -1;
    }

    return ORBIS_OK;
}

int VideoOutDriver::ChangeBufferAttribute(VideoOutPort* port, s32 attributeIndex,
                                          const BufferAttribute* attribute) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (!IsBufferOptionValid(attribute->option)) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_OPTION;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "attributeIndex = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             attributeIndex, GetPixelFormatString(attribute->pixel_format), attribute->aspect_ratio,
             static_cast<u32>(attribute->tiling_mode), attribute->width, attribute->height,
             attribute->pitch_in_pixel, attribute->option);

    std::unique_lock lock{port->port_mutex};
    std::memcpy(&port->groups[attributeIndex].attrib, attribute, sizeof(BufferAttribute));
    return 0;
}

/// psport: memory per statistics window: the kernel's count for the game (VRAM and GTT of its
/// DRM clients, RSS) and the parts we know of. GTT holds the game's direct memory (fixed).
static void PrintMemory() {
    u64 vram_kib = 0, gtt_kib = 0;
    std::vector<u64> clients;
    if (DIR* dir = opendir("/proc/self/fdinfo")) {
        while (const dirent* entry = readdir(dir)) {
            char path[64];
            std::snprintf(path, sizeof(path), "/proc/self/fdinfo/%s", entry->d_name);
            FILE* file = std::fopen(path, "r");
            if (!file) {
                continue;
            }
            char line[160];
            bool drm = false;
            unsigned long long client = 0, vram = 0, gtt = 0;
            while (std::fgets(line, sizeof(line), file)) {
                drm |= std::strncmp(line, "drm-driver:", 11) == 0;
                std::sscanf(line, "drm-client-id: %llu", &client);
                std::sscanf(line, "drm-memory-vram: %llu", &vram);
                std::sscanf(line, "drm-memory-gtt: %llu", &gtt);
            }
            std::fclose(file);
            // Duplicated descriptors share a client.
            if (drm && std::find(clients.begin(), clients.end(), client) == clients.end()) {
                clients.push_back(client);
                vram_kib += vram;
                gtt_kib += gtt;
            }
        }
        closedir(dir);
    }
    unsigned long long size_pages = 0, rss_pages = 0;
    if (FILE* statm = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(statm, "%llu %llu", &size_pages, &rss_pages) != 2) {
            rss_pages = 0;
        }
        std::fclose(statm);
    }
    const u64 rss = u64(rss_pages) * u64(ps_host_vm_page_size());
    const u64 device = PsStats::g_cb_device_alloc.load() - PsStats::g_cb_device_free.load();
    u64 vma_blocks = 0, vma_used = 0;
    Vulkan::VmaDeviceUsage(vma_blocks, vma_used);
    std::printf("Memory: VRAM %llu MiB, GTT %llu MiB, RSS %llu MiB; Vulkan memory %llu MiB "
                "allocated (VMA blocks %llu MiB, %llu MiB of them used); Vulkan images %llu MiB; "
                "cached images %llu MiB in %llu; guest blocks in VRAM %llu MiB allocated, "
                "%llu MiB of it unused (%llu MiB moved back idle, %llu MiB unmapped, %llu MiB freed; %llu chunks, %llu emptied, blocks kept: %llu GPU-written, %llu not direct memory); texture collector: usage %llu MiB, starts at %llu MiB, %llu images freed, %llu GPU-written kept, %llu passes, %llu skipped in %llu backoffs\n",
                (unsigned long long)(vram_kib >> 10), (unsigned long long)(gtt_kib >> 10),
                (unsigned long long)(rss >> 20), (unsigned long long)(device >> 20),
                (unsigned long long)(vma_blocks >> 20), (unsigned long long)(vma_used >> 20),
                (unsigned long long)(PsStats::g_cb_vk_image.load() >> 20),
                (unsigned long long)(PsStats::g_cb_live_image.load() >> 20),
                (unsigned long long)PsStats::g_c_live_images.load(),
                (unsigned long long)(PsStats::g_cb_residency_alloc.load() >> 20),
                (unsigned long long)(PsStats::g_cb_residency_unused.load() >> 20),
                (unsigned long long)(PsStats::g_cb_vram_idle.exchange(0) >> 20),
                (unsigned long long)(PsStats::g_cb_vram_unmapped.exchange(0) >> 20),
                (unsigned long long)(PsStats::g_cb_vram_chunks_freed.exchange(0) >> 20),
                (unsigned long long)PsStats::g_c_residency_chunks.load(),
                (unsigned long long)PsStats::g_c_evacuations.exchange(0),
                (unsigned long long)PsStats::g_evac_kept_gpu.exchange(0),
                (unsigned long long)PsStats::g_evac_kept_other.exchange(0),
                (unsigned long long)(PsStats::g_cb_gc_used.load() >> 20),
                (unsigned long long)(PsStats::g_cb_gc_trigger.load() >> 20),
                (unsigned long long)PsStats::g_c_gc_freed_images.exchange(0),
                (unsigned long long)PsStats::g_c_gc_kept_images.exchange(0),
                (unsigned long long)PsStats::g_c_gc_passes.exchange(0),
                (unsigned long long)PsStats::g_c_gc_skipped_passes.exchange(0),
                (unsigned long long)PsStats::g_c_gc_backoffs.exchange(0));
}

void VideoOutDriver::Flip(const Request& req) {
    // Update HDR status before presenting, then present the frame (psport: on the swap thread).
    RunPresenter([this, frame = req.frame, hdr = req.port->is_hdr] {
        presenter->SetHDR(hdr);
        presenter->Present(frame);
    });
    Vulkan::FrameCapture::OnFlip(req.index >= 0 ? req.port->buffer_slots[req.index].address_left
                                                : 0);

    // psport: PS_FRAME_STATS=1 prints flip rate and frame time spread every 5 seconds.
    static const bool frame_stats = EmulatorSettingsImpl::Flag("PS_FRAME_STATS", false);
    if (frame_stats) {
        using Clock = std::chrono::steady_clock;
        static Clock::time_point window_start = Clock::now(), last = window_start;
        static u64 window_tsc = __rdtsc();
        static u32 frames;
        static double worst_ms;
        const auto now = Clock::now();
        const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count();
        worst_ms = std::max(worst_ms, frame_ms);
        static std::vector<double> intervals;
        intervals.push_back(frame_ms);
        last = now;
        // Stall diagnostics: what happened during a long frame.
        static u64 last_gpu_ns, last_images, last_image_bytes, last_buffer_bytes;
        static u64 last_t[6], last_minflt, last_sigf, last_pc, last_pp, last_rc, last_rp;
        const u64 pc = PsStats::g_c_protect_calls.load(), pp = PsStats::g_c_protect_pages.load(),
                  rc = PsStats::g_c_protect_revoke_calls.load(), rp = PsStats::g_c_protect_revoke_pages.load();
        const u64 minflt = PsStats::g_c_gpu_minor_faults.load(), sigf = PsStats::g_c_gpu_signal_faults.load();
        static u64 last_copy_cpu, last_copy_sys, last_copy_flt;
        const u64 copy_cpu = PsStats::g_t_copy_cpu.load(), copy_sys = PsStats::g_copy_sys_us.load(),
                  copy_flt = PsStats::g_copy_minflt.load();
        static u64 last_proc_flt, last_copy_ns, last_copy_bytes, last_rf, last_trf, last_twf;
        const u64 rf = PsStats::g_c_read_faults.load(), trf = PsStats::g_t_read_faults.load(),
                  twf = PsStats::g_t_write_faults.load();
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("       fault handlers: %llu read faults %.1f ms, write faults %.1f ms\n",
                        static_cast<unsigned long long>(rf - last_rf), (trf - last_trf) / 1e6,
                        (twf - last_twf) / 1e6);
        }
        last_rf = rf;
        last_trf = trf;
        last_twf = twf;
        const u64 copy_ns = PsStats::g_t_copy.load(), copy_bytes = PsStats::g_cb_copy.load();
        u64 proc_flt = 0;
#ifndef _WIN32
        if (rusage usage{}; getrusage(RUSAGE_SELF, &usage) == 0) {
            proc_flt = usage.ru_minflt;
        }
#endif
        const u64 t_now[6] = {PsStats::g_t_resident.load(), PsStats::g_t_protect.load(),
                              PsStats::g_t_image_create.load(), PsStats::g_t_refresh.load(),
                              PsStats::g_t_staging.load(), PsStats::g_t_host_wait.load()};
        static u64 last_draws, last_dispatches, last_subs, last_sys, last_user, last_invol, last_vol;
        const u64 draws = PsStats::g_c_draws.load(), dispatches = PsStats::g_c_dispatches.load(),
                  subs = PsStats::g_c_submissions.load(), sys_us = PsStats::g_gpu_sys_us.load(),
                  user_us = PsStats::g_gpu_user_us.load(), invol = PsStats::g_c_gpu_invol_switches.load(),
                  vol = PsStats::g_c_gpu_vol_switches.load();
        u64 gpu_ns = 0;
        if (const int clock = PsStats::g_gpu_thread_clock.load(); clock != -1) {
            timespec ts{};
            clock_gettime(static_cast<clockid_t>(clock), &ts);
            gpu_ns = u64(ts.tv_sec) * 1000000000ull + u64(ts.tv_nsec);
        }
        const u64 images = PsStats::g_images_registered.load();
        const u64 image_bytes = PsStats::g_cb_image_upload.load();
        const u64 buffer_bytes = PsStats::g_cb_buffer_upload.load();
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("Stall: %.1f ms frame; GPU thread on CPU %.1f ms; %llu images registered, "
                        "%.1f MB image uploads, %.1f MB buffer uploads\n",
                        frame_ms, (gpu_ns - last_gpu_ns) / 1e6,
                        static_cast<unsigned long long>(images - last_images),
                        (image_bytes - last_image_bytes) / 1e6,
                        (buffer_bytes - last_buffer_bytes) / 1e6);
            std::printf("       %llu draws, %llu dispatches, %llu submissions; GPU thread user %.1f ms, "
                        "kernel %.1f ms, %llu preempted, %llu waits\n",
                        static_cast<unsigned long long>(draws - last_draws),
                        static_cast<unsigned long long>(dispatches - last_dispatches),
                        static_cast<unsigned long long>(subs - last_subs), (user_us - last_user) / 1e3,
                        (sys_us - last_sys) / 1e3, static_cast<unsigned long long>(invol - last_invol),
                        static_cast<unsigned long long>(vol - last_vol));
        }
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("       ms in: resident %.1f, protect %.1f, image create %.1f, "
                        "image refresh %.1f, staging %.1f, waiting for host copies %.1f\n",
                        (t_now[0] - last_t[0]) / 1e6, (t_now[1] - last_t[1]) / 1e6,
                        (t_now[2] - last_t[2]) / 1e6, (t_now[3] - last_t[3]) / 1e6,
                        (t_now[4] - last_t[4]) / 1e6, (t_now[5] - last_t[5]) / 1e6);
        }
        static std::array<u64, 12> last_layer{};
        static u64 last_mprotects = 0, last_entries = 0;
        std::array<u64, 12> layer_now{};
        for (size_t i = 0; i < layer_now.size(); ++i) {
            layer_now[i] = PsStats::g_t_layer[i].load(std::memory_order_relaxed);
        }
        const u64 mprotects = PsStats::g_c_layer_mprotects.load(std::memory_order_relaxed);
        const u64 entries = PsStats::g_layer_entries_written.load(std::memory_order_relaxed);
        if (frame_ms > 40.0 && last_gpu_ns != 0 && layer_now != last_layer) {
            const auto ms = [&](size_t i) { return (layer_now[i] - last_layer[i]) / 1e6; };
            std::printf("       layer memory ms: traps set/cleared %.1f (%llu mprotect), "
                        "to VRAM %.1f, back in place %.1f, trap hits %.1f, yield %.1f, "
                        "volatile %.1f, republish %.1f (%llu entries: staging %.1f, guest view %.1f, "
                        "mirrors %.1f, copy %.1f), paged uploads %.1f\n",
                        ms(0), static_cast<unsigned long long>(mprotects - last_mprotects), ms(1),
                        ms(2), ms(3), ms(4), ms(5), ms(6),
                        static_cast<unsigned long long>(entries - last_entries), ms(8), ms(9),
                        ms(10), ms(11), ms(7));
        }
        last_layer = layer_now;
        last_mprotects = mprotects;
        last_entries = entries;
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("       GPU thread page faults %llu (process %llu), protection faults %llu; "
                        "protect calls %llu (%llu pages), of which write-revoking %llu (%llu pages)\n",
                        static_cast<unsigned long long>(minflt - last_minflt),
                        static_cast<unsigned long long>(proc_flt - last_proc_flt),
                        static_cast<unsigned long long>(sigf - last_sigf),
                        static_cast<unsigned long long>(pc - last_pc),
                        static_cast<unsigned long long>(pp - last_pp),
                        static_cast<unsigned long long>(rc - last_rc),
                        static_cast<unsigned long long>(rp - last_rp));
        }
        last_pc = pc;
        last_pp = pp;
        last_rc = rc;
        last_rp = rp;
        last_minflt = minflt;
        if (frame_ms > 40.0 && last_gpu_ns != 0 && copy_ns > last_copy_ns) {
            std::printf("       guest copies %.1f MB in %.1f thread-ms, %.1f ms on CPU (kernel %.1f ms, "
                        "%llu page faults in large copies) (%.2f GB/s per thread)\n",
                        (copy_bytes - last_copy_bytes) / 1e6, (copy_ns - last_copy_ns) / 1e6,
                        (copy_cpu - last_copy_cpu) / 1e6, (copy_sys - last_copy_sys) / 1e3,
                        static_cast<unsigned long long>(copy_flt - last_copy_flt),
                        double(copy_bytes - last_copy_bytes) / double(copy_ns - last_copy_ns));
        }
        // psport: PS_FRAME_LOG=path (with PS_FRAME_STATS): one line per flip, to find what the
        // long frames (stutter) have in common.
        static FILE* const frame_log = [] () -> FILE* {
            const char* path = std::getenv("PS_FRAME_LOG");
            FILE* file = path && *path ? std::fopen(path, "w") : nullptr;
            if (file) {
                std::fprintf(file, "t_s,frame_ms,present_wait_ms,tick_wait_ms,stage_a_cpu_ms,"
                                   "images,image_mb,buffer_mb,protect_ms,resident_ms,create_ms,"
                                   "refresh_ms,write_fault_ms,read_faults,guest_copy_mb,draws,"
                                   "dispatches,submissions,compiles,kernel_ms,alloc_mb,"
                                   "free_mb\n");
            }
            return file;
        }();
        if (frame_log) {
            static const auto log_start = now;
            static u64 log_twf, log_tick, log_present, log_compiles, log_rf;
            static u64 log_alloc, log_free;
            const u64 tick = PsStats::g_tick_wait_ns.load(), present = PsStats::g_present_wait_ns.load();
            const u64 compiles_now = Vulkan::g_bb_compiles.load();
            // g_tick_wait_ns and the compile count are reset every stats window.
            const auto delta = [](u64 now_value, u64& last_value) {
                const u64 d = now_value >= last_value ? now_value - last_value : now_value;
                last_value = now_value;
                return d;
            };
            std::fprintf(frame_log,
                         "%.4f,%.2f,%.2f,%.2f,%.2f,%llu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%llu,"
                         "%.2f,%llu,%llu,%llu,%llu,%.2f,%.1f,%.1f\n",
                         std::chrono::duration<double>(now - log_start).count(), frame_ms,
                         delta(present, log_present) / 1e6, delta(tick, log_tick) / 1e6,
                         last_gpu_ns ? (gpu_ns - last_gpu_ns) / 1e6 : 0.0,
                         static_cast<unsigned long long>(images - last_images),
                         (image_bytes - last_image_bytes) / 1e6,
                         (buffer_bytes - last_buffer_bytes) / 1e6, (t_now[1] - last_t[1]) / 1e6,
                         (t_now[0] - last_t[0]) / 1e6, (t_now[2] - last_t[2]) / 1e6,
                         (t_now[3] - last_t[3]) / 1e6, delta(twf, log_twf) / 1e6,
                         static_cast<unsigned long long>(delta(rf, log_rf)),
                         (copy_bytes - last_copy_bytes) / 1e6,
                         static_cast<unsigned long long>(draws - last_draws),
                         static_cast<unsigned long long>(dispatches - last_dispatches),
                         static_cast<unsigned long long>(subs - last_subs),
                         static_cast<unsigned long long>(delta(compiles_now, log_compiles)),
                         last_gpu_ns ? (sys_us - last_sys) / 1e3 : 0.0,
                         delta(PsStats::g_cb_device_alloc.load(), log_alloc) / 1e6,
                         delta(PsStats::g_cb_device_free.load(), log_free) / 1e6);
            static u32 unflushed = 0;
            if (++unflushed >= 120) {
                std::fflush(frame_log);
                unflushed = 0;
            }
        }
        last_copy_ns = copy_ns;
        last_copy_cpu = copy_cpu;
        last_copy_sys = copy_sys;
        last_copy_flt = copy_flt;
        last_copy_bytes = copy_bytes;
        last_proc_flt = proc_flt;
        last_sigf = sigf;
        std::copy(std::begin(t_now), std::end(t_now), std::begin(last_t));
        last_draws = draws;
        last_dispatches = dispatches;
        last_subs = subs;
        last_sys = sys_us;
        last_user = user_us;
        last_invol = invol;
        last_vol = vol;
        last_gpu_ns = gpu_ns;
        last_images = images;
        last_image_bytes = image_bytes;
        last_buffer_bytes = buffer_bytes;
        ++frames;
        const double window = std::chrono::duration<double>(now - window_start).count();
        if (window >= 5.0) {
            const u32 compiles = Vulkan::g_bb_compiles.exchange(0);
            const u64 compile_ns = Vulkan::g_bb_compile_ns.exchange(0);
            const u64 direct = Vulkan::Scheduler::direct_recordings.exchange(0);
            const u64 faults = PsStats::g_c_tracker_faults.exchange(0);
            // GPU command thread CPU time per draw: comparable between builds even when the scene
            // (and so the frame rate) differs a little.
            static u64 window_draws = 0, window_gpu_us = 0;
            const u64 all_draws = PsStats::g_c_draws.load();
            const u64 gpu_us = PsStats::g_gpu_user_us.load() + PsStats::g_gpu_sys_us.load();
            const double us_per_draw = all_draws > window_draws
                                           ? double(gpu_us - window_gpu_us) / (all_draws - window_draws)
                                           : 0.0;
            const double draws_per_frame = frames ? double(all_draws - window_draws) / frames : 0.0;
            const u64 window_draw_count = all_draws - window_draws;
            window_draws = all_draws;
            window_gpu_us = gpu_us;
            char sz_appended[160];
            int cb_appended = 0;
            static u64 window_busy_cycles = 0;
            const u64 tsc = __rdtsc();
            if (const auto* p_busy = PsStats::g_p_stage_b_busy_cycles.load(std::memory_order_acquire)) {
                const u64 busy_cycles = p_busy->load(std::memory_order_relaxed);
                const double tsc_hz = double(tsc - window_tsc) / window;
                cb_appended = std::snprintf(
                    sz_appended, sizeof(sz_appended), "; stage B %.2f us/draw, busy %.1f%%",
                    window_draw_count ? 1e6 * double(busy_cycles - window_busy_cycles) / tsc_hz / window_draw_count
                                      : 0.0,
                    tsc > window_tsc ? 100.0 * double(busy_cycles - window_busy_cycles) / double(tsc - window_tsc)
                                     : 0.0);
                window_busy_cycles = busy_cycles;
            } else {
                cb_appended = std::snprintf(sz_appended, sizeof(sz_appended), "; stage B off");
            }
            window_tsc = tsc;
            double gpu_busy_ms = -1.0;
            u64 busy_frames = 0;
            if (PsStats::g_is_gpu_busy_sampled.load(std::memory_order_relaxed)) {
                busy_frames = PsStats::g_c_gpu_busy_frames.exchange(0);
                gpu_busy_ms = busy_frames ? PsStats::g_gpu_busy_ns.exchange(0) / (1e6 * double(busy_frames)) : -1.0;
                std::snprintf(sz_appended + cb_appended, sizeof(sz_appended) - cb_appended,
                              "; GPU busy %.2f ms/frame (%llu frames sampled, %llu not ready)",
                              std::max(gpu_busy_ms, 0.0), static_cast<unsigned long long>(busy_frames),
                              static_cast<unsigned long long>(PsStats::g_c_gpu_busy_unread.exchange(0)));
            } else {
                std::snprintf(sz_appended + cb_appended, sizeof(sz_appended) - cb_appended, "; GPU busy n/a");
            }
            std::printf("Frame stats: %.1f FPS, worst frame %.1f ms (vblank %u Hz); "
                        "%u shader/pipeline compiles, %.1f ms; %llu recorder syncs; "
                        "%.0f write faults/s, %lld hot pages; GPU thread %.2f us/draw, "
                        "%.0f draws/frame, idle %.1f%%; blocked: recorder %.1f%%, host copies "
                        "%.1f%% (%.0f/frame, %.0f/frame not needed), copy threads %.1f%%, GPU ticks %.1f%%; "
                        "reduced-size draws %.0f/frame of %.0f in the scene%s\n",
                        frames / window, worst_ms, EmulatorSettings.GetVblankFrequency(), compiles,
                        compile_ns / 1e6, static_cast<unsigned long long>(direct),
                        faults / window, static_cast<long long>(PsStats::g_c_hot_pages.load()),
                        us_per_draw, draws_per_frame,
                        PsStats::g_gpu_idle_ns.exchange(0) / (window * 1e7),
                        PsStats::g_sync_recording_ns.exchange(0) / (window * 1e7),
                        PsStats::g_host_copies_wait_ns.exchange(0) / (window * 1e7),
                        frames ? double(PsStats::g_c_host_copy_waits.exchange(0)) / frames : 0.0,
                        frames ? double(PsStats::g_host_copy_waits_skipped.exchange(0)) / frames : 0.0,
                        PsStats::g_copy_threads_wait_ns.exchange(0) / (window * 1e7),
                        PsStats::g_tick_wait_ns.exchange(0) / (window * 1e7),
                        frames ? double(PsStats::g_c_reduced_draws.exchange(0)) / frames : 0.0,
                        frames ? double(PsStats::g_c_scene_draws.exchange(0)) / frames : 0.0,
                        sz_appended);
            if (const u64 c_hits = PsStats::g_c_spec_key_hits.exchange(0),
                c_builds = PsStats::g_c_spec_builds.exchange(0);
                frames && c_hits + c_builds != 0) {
                std::printf("Shader specializations: %.0f/frame reused by equal inputs, %.0f/frame "
                            "built and compared\n",
                            c_hits / double(frames), c_builds / double(frames));
            }
            if (PsNativeProbe::g_is_enabled) {
                PsNativeProbe::PrintWindow(window, frames, gpu_busy_ms, busy_frames);
            }
            VideoCore::PageManager::ReportFaultSites();
            if (const u64 notes = PsStats::g_c_cpu_write_notes.exchange(0)) {
                std::printf("Write notices: %.0f/s, %.2f MB/s (libc copies over pages the GPU side "
                            "watches)\n",
                            notes / window, PsStats::g_cb_cpu_write_note.exchange(0) / (window * 1e6));
            }
            Vulkan::Breadcrumbs::PrintProgress();
            PrintMemory();
            if (const u64 in_place = PsStats::g_cb_bound_in_place.exchange(0)) {
                std::printf("Buffer bindings: %.1f MB/frame in place (%.1f GPU-written), %.1f MB/frame "
                            "VRAM copies\n",
                            in_place / (frames * 1e6),
                            PsStats::g_cb_bound_in_place_written.exchange(0) / (frames * 1e6),
                            PsStats::g_cb_bound_vram.exchange(0) / (frames * 1e6));
            }
            {
                const u64 updates = PsStats::g_c_gpu_data_updates.exchange(0);
                const u64 copied_back = PsStats::g_c_copied_back_blocks.exchange(0);
                const u64 readbacks = PsStats::g_c_readbacks.exchange(0);
                const u64 late = PsStats::g_c_late_vram_writes.exchange(0);
                if (updates + copied_back + readbacks + late != 0) {
                    std::printf("GPU data in VRAM: %.1f command writes/s put into it, %.1f exact writes/s "
                                "(labels, CPU bytes beside GPU data), %.1f blocks/s copied back, "
                                "%.1f readbacks/s\n",
                                updates / window, late / window, copied_back / window,
                                readbacks / window);
                }
                const u64 drops = PsStats::g_c_overwrite_drops.exchange(0);
                const u64 kept = PsStats::g_c_overwrite_drops_kept.exchange(0);
                if (drops + kept != 0) {
                    std::printf("GPU data overwritten by the CPU: %.1f writes/s dropped it instead of a "
                                "readback (%.2f MB/s of whole pages), %.1f page runs/s kept for one "
                                "(GPU write not done)\n",
                                drops / window, PsStats::g_cb_overwrite_drop.exchange(0) / (window * 1e6),
                                kept / window);
                }
            }
            {
                const u64 split = PsStats::g_c_arena_spans_split.exchange(0);
                const u64 clamped = PsStats::g_c_arena_spans_clamped.exchange(0);
                const u64 failed = PsStats::g_c_arena_spans_failed.exchange(0);
                if (split + clamped + failed != 0) {
                    std::printf("Buffer arenas over maxBufferSize: %llu ranges given their own "
                                "pages, %llu clamped, %llu without an arena\n",
                                static_cast<unsigned long long>(split),
                                static_cast<unsigned long long>(clamped),
                                static_cast<unsigned long long>(failed));
                }
            }
            Libraries::Kernel::ReportEqueueWaits(frames);
            if (const Game::Profile* game = Game::Active(); game && game->pfn_report_stats) {
                game->pfn_report_stats();
            }
            runtime_wait_report(frames);
            for (std::size_t i = 0; i < PsStats::g_range_allocators.size(); ++i) {
                if (const u64 a = PsStats::g_range_allocators[i].load()) {
                    std::printf("%s %#llx: %llu live, %.1f MB", i ? ";" : "GPU range allocators:",
                                (unsigned long long)a, (unsigned long long)PsStats::g_range_live[i].load(),
                                PsStats::g_range_bytes[i].load() / 1e6);
                }
            }
            if (PsStats::g_range_allocators[0].load()) {
                std::printf("\n");
            }
            std::printf("Gnm: %.1f sceGnmSubmitDone/frame, %.1f sceGnmAreSubmitsAllowed/frame, %.1f refused/frame; "
                        "guest waited for the previous frame %.1fx %.2f ms/frame; %.1f compute queue submissions/frame\n",
                        PsStats::g_c_submit_done_calls.exchange(0) / double(frames),
                        PsStats::g_c_submits_allowed_queries.exchange(0) / double(frames),
                        PsStats::g_submits_refused.exchange(0) / double(frames),
                        PsStats::g_c_gnm_frame_waits.exchange(0) / double(frames),
                        PsStats::g_gnm_frame_wait_ns.exchange(0) / (1e6 * double(frames)),
                        PsStats::g_c_asc_submits.exchange(0) / double(frames));
            if (const u64 guarded = PsStats::g_cb_submit_guard.exchange(0)) {
                std::printf("Gnm: overlap guard checksummed %.1f KB/frame in %.1f us/frame\n",
                            guarded / (1e3 * double(frames)),
                            PsStats::g_submit_guard_ns.exchange(0) / (1e3 * double(frames)));
            }
            std::printf("EOP fences: %llu decoded, %llu labels written, %lld pending; %.1f labels/frame "
                        "written by the GPU\n",
                        (unsigned long long)PsStats::g_eop_decoded.load(),
                        (unsigned long long)PsStats::g_eop_written.load(),
                        (long long)(PsStats::g_eop_decoded.load() - PsStats::g_eop_written.load()),
                        PsStats::g_c_gpu_labels.exchange(0) / double(frames));
            if (const u64 early = PsStats::g_c_idle_flushes.exchange(0)) {
                std::printf("Honest labels: %.1f submissions/frame sent early (GPU idle)\n",
                            early / double(frames));
            }
            {
                uint64_t sleeps = 0, sleep_ns = 0;
                runtime_sleep_stats(&sleeps, &sleep_ns);
                if (sleeps != 0 && frames != 0) {
                    std::printf("Guest sleeps per frame: %.1f, %.2f ms\n", sleeps / double(frames),
                                sleep_ns / (frames * 1e6));
                }
            }
            if (const u64 copies = PsStats::g_c_shadow_copies.exchange(0)) {
                std::printf("Shadow copies: %.0f/frame, %.1f MB/frame (in-place data the CPU writes, "
                            "copied into VRAM for reading)\n",
                            copies / double(frames), PsStats::g_cb_shadow.exchange(0) / (frames * 1e6));
            }
            if (const u64 tilings = PsStats::g_c_local_tilings.exchange(0)) {
                std::printf("Local tiling: %.1f images/frame, %.1f MB/frame tiled in VRAM and copied to "
                            "system memory\n",
                            tilings / double(frames), PsStats::g_cb_local_tiling.exchange(0) / (frames * 1e6));
            }
            {
                const u64 c_readbacks = PsStats::g_c_tiled_readbacks.exchange(0);
                const u64 c_over_bound = PsStats::g_c_tiled_readbacks_over_bound.exchange(0);
                const u64 c_untileable = PsStats::g_c_tiled_readbacks_untileable.exchange(0);
                if (c_readbacks != 0 || c_untileable != 0) {
                    std::printf("Tiled readbacks: %.1f images/frame, %.1f KB/frame written back for the "
                                "CPU; skipped %.1f binds/frame over PS_READBACK_TILED_KB, %.1f/frame "
                                "without a tiler\n",
                                c_readbacks / double(frames),
                                PsStats::g_cb_tiled_readback.exchange(0) / (frames * 1e3),
                                c_over_bound / double(frames), c_untileable / double(frames));
                }
            }
            if (const u64 allocs = PsStats::g_c_gpu_range_allocs.exchange(0)) {
                std::printf("Guest GPU memory: %.0f ranges/s handed out, %.2f MB/s\n", allocs / window,
                            PsStats::g_cb_gpu_range_alloc.exchange(0) / (window * 1e6));
            }
            // psport: parallel Vulkan recording (vk_scheduler.h): command buffer segments.
            if (const u64 submits = Vulkan::Scheduler::recorded_submissions.exchange(0)) {
                const u64 segments = Vulkan::Scheduler::recorded_segments.exchange(0);
                std::printf("Recording: %.1f submissions/frame, %.2f command buffers each\n",
                            frames ? double(submits) / frames : 0.0, double(segments) / submits);
            }
            PsWaitTrace::Report(window);
            // Frame pacing: spread of the guest flip intervals (judder that the mean hides).
            if (intervals.size() > 2) {
                std::vector<double> sorted = intervals;
                std::sort(sorted.begin(), sorted.end());
                const double median = sorted[sorted.size() / 2];
                double sum = 0, sq = 0;
                u32 spikes = 0;
                for (const double ms : intervals) {
                    sum += ms;
                    sq += ms * ms;
                    spikes += ms > 1.5 * median;
                }
                const double mean = sum / intervals.size();
                std::printf("Frame pacing: median %.2f ms, stddev %.2f ms, p99 %.2f ms, "
                            "%u frames over 1.5x median\n",
                            median, std::sqrt(std::max(0.0, sq / intervals.size() - mean * mean)),
                            sorted[std::min(sorted.size() - 1, sorted.size() * 99 / 100)], spikes);
            }
            intervals.clear();
            window_start = now;
            frames = 0;
            worst_ms = 0;
        }
    }

    // psport PS_HONEST_FLIPS=1 (experiment): the flip completes once the GPU has finished the
    // frame, as on the PS4, where the display flips at a vblank after the end of the frame's
    // commands, instead of when the frame is queued. It did not change how often the game drew
    // every light with FSR on (2 of 4 route runs), so it stays off.
    static const bool honest_flips = [] {
        const char* env = std::getenv("PS_HONEST_FLIPS");
        return env && env[0] == '1';
    }();
    if (honest_flips) {
        presenter->WaitRendered(req.frame);
    }

    // psport: the previous buffer is released before the flip event, as the display does, so
    // that a game woken by the event and locking that buffer again at once is not released by
    // this flip after its own label write.
    auto* port = req.port;
    {
        std::scoped_lock lock{port->vo_mutex};
        if (port->prev_index != -1) {
            port->buffer_labels[port->prev_index] = 0;
            port->vo_cv.notify_one();
        }
        port->prev_index = req.index;
    }

    {
        std::unique_lock lock{port->port_mutex};
        auto& flip_status = port->flip_status;
        flip_status.count++;
        flip_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
        flip_status.tsc = Libraries::Kernel::sceKernelReadTsc();
        flip_status.flip_arg = req.flip_arg;
        flip_status.current_buffer = req.index;
        if (req.eop) {
            --flip_status.gc_queue_num;
        }
        --flip_status.flip_pending_num;

        // Trigger flip events for the port.
        for (auto event : port->flip_events) {
            auto equeue = Kernel::GetEqueue(event);
            if (equeue != nullptr) {
                equeue->TriggerEvent(
                    static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                    Kernel::OrbisKernelEvent::Filter::VideoOut,
                    reinterpret_cast<void*>(static_cast<u64>(OrbisVideoOutInternalEventId::Flip) |
                                            (req.flip_arg << 16)));
            }
        }
    }
}

void VideoOutDriver::DrawBlankFrame() {
    RunPresenter([this] {
        const auto empty_frame = presenter->PrepareBlankFrame(true);
        presenter->Present(empty_frame, false, false);
    }, true);
}

void VideoOutDriver::DrawLastFrame() {
    RunPresenter([this] {
        const auto frame = presenter->PrepareLastFrame();
        if (frame != nullptr) {
            presenter->Present(frame, true);
        }
    }, true);
}

bool VideoOutDriver::SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg,
                                bool is_eop /*= false*/) {
    {
        std::unique_lock lock{port->port_mutex};
        if (index != -1 && port->flip_status.flip_pending_num > 16) {
            LOG_ERROR(Lib_VideoOut, "Flip queue is full");
            return false;
        }

        if (is_eop) {
            ++port->flip_status.gc_queue_num;
        }
        ++port->flip_status.flip_pending_num; // integral GPU and CPU pending flips counter
        port->flip_status.submit_tsc = Libraries::Kernel::sceKernelReadTsc();
    }

    if (!is_eop) {
        // Non EOP flips can arrive from any thread so ask GPU thread to perform them
        liverpool->SendCommand([=, this]() { SubmitFlipInternal(port, index, flip_arg, is_eop); });
    } else {
        SubmitFlipInternal(port, index, flip_arg, is_eop);
    }

    return true;
}

void VideoOutDriver::SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop) {
    Vulkan::Frame* frame;
    if (index == -1) {
        frame = presenter->PrepareBlankFrame(false);
    } else if (const auto& buffer = port->buffer_slots[index]; buffer.group_index < 0) {
        LOG_ERROR_COUNTED(Lib_VideoOut, "Flip of unregistered buffer {}, shown blank", index);
        frame = presenter->PrepareBlankFrame(false);
    } else {
        const auto& group = port->groups[buffer.group_index];
        frame = presenter->PrepareFrame(group, buffer.address_left);
    }

    {
        std::scoped_lock lock{mutex};
        requests.push({
            .frame = frame,
            .port = port,
            .flip_arg = flip_arg,
            .index = index,
            .eop = is_eop,
        });
    }
    request_cv.notify_one();
}

// psport PS_VRR: the highest frame rate that keeps a variable refresh display in its range, 3 FPS
// or 2.5% under its refresh rate: at the refresh rate itself FIFO queues frames (a frame or two of
// latency). Follows Supermedo/bloodborne_pc 3ec217b (GPL-2.0-or-later).
static u32 GetVrrFrameCap(u32 refresh_hz) {
    const u32 margin = std::max(3u, refresh_hz / 40);
    return refresh_hz > margin ? refresh_hz - margin : 0;
}

// The frame rate VideoOut keeps now, 0 for none: PS_FPS_LIMIT, held under the display's refresh
// rate with PS_VRR, and lowered by frame generation while FIFO shows its generated frames
// (PsSettings::frame_gen_flip_limit, set by the Presenter) so that they fit too. The refresh rate is
// read each time: it is known once the window is on a display, and changes with the display.
static u32 GetFrameLimitNow() {
    u32 limit = EmulatorSettings.GetFrameLimit();
    if (EmulatorSettings.IsVrr() && (limit != 0 || EmulatorSettings.IsUncappedVblank())) {
        static std::atomic<int> s_reported_hz{-1};
        const int refresh_hz = PsSettings::Get().display_refresh_hz.load(std::memory_order_relaxed);
        const u32 cap = refresh_hz > 0 ? GetVrrFrameCap(u32(refresh_hz)) : 0;
        if (s_reported_hz.exchange(refresh_hz, std::memory_order_relaxed) != refresh_hz) {
            if (cap != 0) {
                std::printf("VRR: frame rate held at %u FPS at most (display %d Hz)\n", cap,
                            refresh_hz);
            } else {
                std::printf("VRR: display refresh rate unknown, frame rate not held under it\n");
            }
        }
        if (cap != 0 && (limit == 0 || limit > cap)) {
            limit = cap;
        }
    }
    const int fg_limit = PsSettings::Get().frame_gen_flip_limit.load(std::memory_order_relaxed);
    return fg_limit > 0 && limit ? std::min(limit, u32(fg_limit)) : limit;
}

// With frame generation limiting the flips, VideoOut keeps the limit as before: the generated
// frames are paced between the game's.
static bool IsPacingAtStart() {
    static const bool is_paced_at_start = EmulatorSettings.IsPacedAtStart();
    return is_paced_at_start &&
           PsSettings::Get().frame_gen_flip_limit.load(std::memory_order_relaxed) <= 0;
}

// Follows Supermedo/bloodborne_pc bfd9b38 (GPL-2.0-or-later): measured there at 120 FPS, about
// 5 ms from the game starting a frame to its present instead of 12. The slots follow the rule of
// PresentThread's limiter below.
void VideoOutDriver::PaceFrameStart() {
    if (!IsPacingAtStart()) {
        return;
    }
    const u32 limit = GetFrameLimitNow();
    if (limit == 0) {
        return;
    }
    const std::chrono::nanoseconds period(1000000000 / limit);
    std::scoped_lock lock{pace_mutex};
    if (std::chrono::steady_clock::now() < next_frame_start) {
        Common::PreciseSleepUntil(next_frame_start);
    }
    const auto started = std::chrono::steady_clock::now();
    next_frame_start = std::max(next_frame_start + period, started + period - period / 16);
}

void VideoOutDriver::PresentThread(std::stop_token token) {
    const std::chrono::nanoseconds vblank_period(1000000000 /
                                                 EmulatorSettings.GetVblankFrequency());

    Common::SetCurrentThreadName("shadPS4:PresentThread");
    Common::SetCurrentThreadRealtime(vblank_period);

    Common::AccurateTimer timer{vblank_period};

    // psport: frame limit (see EmulatorSettings::GetFrameLimit). A request waits in the queue
    // until its slot. The flip times are the frame times the game sees (flip status), so the next
    // slot is a period after the planned one but never sooner than a period minus `slack` after
    // the flip made: on a fixed grid the frame after a late one flipped early (single 6 ms
    // intervals at a cap of 120), and counting only from the flip added the wake-up delay to
    // every frame (116 FPS at 120). Slots are waited for precisely (PreciseSleepUntil). With
    // PS_PACE_AT_START the game's thread waits for them instead (PaceFrameStart) and a finished
    // frame is shown at once.
    const u32 frame_limit = EmulatorSettings.GetFrameLimit();
    const auto get_frame_period = [] {
        const u32 limit = IsPacingAtStart() ? 0 : GetFrameLimitNow();
        return limit ? std::chrono::nanoseconds(1000000000 / limit) : std::chrono::nanoseconds(0);
    };
    auto frame_period = get_frame_period();
    const auto get_next_slot = [&](std::chrono::steady_clock::time_point slot) {
        const auto slack = frame_period / 16;
        return std::max(slot + frame_period,
                        std::chrono::steady_clock::now() + frame_period - slack);
    };
    auto next_flip = std::chrono::steady_clock::now();
    std::printf("VideoOut: vblank %u Hz, frame limit %u FPS%s, kept %s\n",
                EmulatorSettings.GetVblankFrequency(), frame_limit,
                EmulatorSettings.IsVrr() ? ", VRR (PS_VRR=1): held under the refresh rate" : "",
                EmulatorSettings.IsPacedAtStart()
                    ? "before the game starts a frame (PS_PACE_AT_START=0: at its flip)"
                    : "at the flip (PS_PACE_AT_START=1: before the game starts a frame)");

    const auto receive_request = [this] -> Request {
        std::scoped_lock lk{mutex};
        if (!requests.empty()) {
            const auto request = requests.front();
            requests.pop();
            return request;
        }
        return {};
    };

    // psport: with a frame limit or the uncapped presets a queued flip is presented as soon as
    // it arrives and its slot allows (no limit: at once), between vblanks, instead of on the
    // next vblank tick.
    const bool immediate_flips = frame_limit != 0 || EmulatorSettings.IsUncappedVblank();

    while (!token.stop_requested()) {
        timer.Start();
        const auto tick_deadline = std::chrono::steady_clock::now() + vblank_period;
        frame_period = get_frame_period();

        if (DebugState.IsGuestThreadsPaused()) {
            DrawLastFrame();
            timer.End();
            continue;
        }

        // Check if it's time to take a request.
        auto& vblank_status = main_port.vblank_status;
        const auto now = std::chrono::steady_clock::now();
        const bool flip_slot = frame_period.count() == 0 || now >= next_flip;
        if (flip_slot && vblank_status.count % (main_port.flip_rate + 1) == 0) {
            const auto request = receive_request();
            if (request && frame_period.count() != 0) {
                next_flip = get_next_slot(next_flip);
            }
            if (!request) {
                if (timer.GetTotalWait().count() < 0) { // Dont draw too fast
                    if (!main_port.is_open) {
                        DrawBlankFrame();
                    } else if (ImGui::Core::MustKeepDrawing()) {
                        DrawLastFrame();
                    }
                }
            } else {
                Flip(request);
                FRAME_END;
            }
        }

        {
            // Needs lock here as can be concurrently read by `sceVideoOutGetVblankStatus`
            std::scoped_lock lock{main_port.vo_mutex};

            // Trigger flip events for the port
            for (auto event : main_port.vblank_events) {
                auto equeue = Kernel::GetEqueue(event);
                if (equeue != nullptr) {
                    equeue->TriggerEvent(
                        static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                        Kernel::OrbisKernelEvent::Filter::VideoOut,
                        reinterpret_cast<void*>(
                            static_cast<u64>(OrbisVideoOutInternalEventId::Vblank) |
                            (vblank_status.count << 16)));
                }
            }

            // Update vblank status
            vblank_status.count++;
            vblank_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
            vblank_status.tsc = Libraries::Kernel::sceKernelReadTsc();
            main_port.vblank_cv.notify_all();
        }

        if (!immediate_flips || main_port.flip_rate != 0) {
            timer.End();
            continue;
        }
        while (!token.stop_requested()) {
            {
                std::unique_lock lk{mutex};
                if (!request_cv.wait_until(lk, tick_deadline,
                                           [&] { return !requests.empty(); })) {
                    break; // next vblank
                }
            }
            if (std::chrono::steady_clock::now() < next_flip) {
                if (next_flip >= tick_deadline) {
                    break;
                }
                Common::PreciseSleepUntil(next_flip);
            }
            const auto request = receive_request();
            if (request) {
                next_flip = get_next_slot(next_flip);
                Flip(request);
                FRAME_END;
            }
        }
        std::this_thread::sleep_until(tick_deadline);
    }
}

} // namespace Libraries::VideoOut
