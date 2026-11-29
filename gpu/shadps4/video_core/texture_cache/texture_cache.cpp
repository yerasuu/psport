// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <limits>
#include <magic_enum/magic_enum.hpp>
#include <xxhash.h>

#include "psport_toggles.h"
#include "psport_free_check.h"
#include "psport_native_probe.h"
#include "psport_small_textures.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "common/scope_exit.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/tile_manager.h"

namespace VideoCore {

static constexpr u64 PageShift = 12;
static constexpr u64 NumFramesBeforeRemoval = 32;

// psport: guest bytes hashed as an upload reads them (CopySparseMemory): unmapped pages as zeros,
// and through the backing view while PS_READBACKS=2 read-protects GPU-written pages. A direct read
// faulted on a texture in memory the guest had not mapped yet (Supermedo e6324aae4b), and on a
// protected page it asked the GPU thread for a readback it cannot do (shadPS4 0918faa025).
static u64 HashGuestMemory(VAddr va_range, u64 cb_range) {
    static const bool s_is_precise =
        EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
    auto* p_memory = Core::Memory::Instance();
    const bool is_mapped = p_memory->ClampRangeSize(va_range, cb_range) == cb_range;
    if (is_mapped && !s_is_precise) {
        return XXH3_64bits(std::bit_cast<const u8*>(va_range), cb_range);
    }
    if (!is_mapped) {
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Image memory {:#x}+{:#x} not wholly mapped: hashed with its unmapped "
                          "pages as zeros",
                          va_range, cb_range);
    }
    thread_local const std::unique_ptr<XXH3_state_t, decltype(&XXH3_freeState)> s_p_state{
        XXH3_createState(), XXH3_freeState};
    if (!s_p_state || XXH3_64bits_reset(s_p_state.get()) != XXH_OK) {
        LOG_ERROR_COUNTED(Render_Vulkan, "No hash state for image memory {:#x}: left unhashed",
                          va_range);
        return 0;
    }
    thread_local std::array<u8, 64_KB> s_chunk;
    while (cb_range != 0) {
        const u64 cb_chunk = std::min<u64>(cb_range, s_chunk.size());
        p_memory->CopySparseMemory(va_range, s_chunk.data(), cb_chunk);
        XXH3_64bits_update(s_p_state.get(), s_chunk.data(), cb_chunk);
        va_range += cb_chunk;
        cb_range -= cb_chunk;
    }
    return XXH3_64bits_digest(s_p_state.get());
}

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& tracker_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, tracker{tracker_}, blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      m_substitutes{instance, scheduler, runtime, buffer_cache},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()},
      m_cb_tiled_readback_limit{u64(EmulatorSettings.GetReadbackTiledLimitKb()) << 10} {
    std::printf("Texture cache: tiled render targets and storage images up to %llu KiB are written "
                "back to the game's memory after each GPU write (PS_READBACK_TILED_KB)\n",
                (unsigned long long)(m_cb_tiled_readback_limit >> 10));

    m_default_sampler = Vulkan::Check<"create the default sampler">(
        instance.GetDevice().createSamplerUnique({
            .magFilter = vk::Filter::eLinear,
            .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eLinear,
            .maxLod = VK_LOD_CLAMP_NONE,
        }));
    if (!m_default_sampler) {
        Vulkan::ReportInitFailure();
    }

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // psport: without VK_EXT_memory_budget the usage counts only images, so the marks come from
    // the device-local heap size (less the system reserve) and stay as set here.
    if (instance.CanReportMemoryUsage()) {
        SetMemoryMarks(instance.GetDeviceMemoryBudgetNow(), "live");
    } else {
        SetMemoryMarks(instance.GetTotalMemoryBudget(), "heap size, no VK_EXT_memory_budget");
    }
}

void TextureCache::SetMemoryMarks(u64 cb_budget, const char* sz_source) {
    static const u64 s_cb_forced_budget = [] {
        const char* sz_env = std::getenv("PS_GC_BUDGET_MB");
        return sz_env && *sz_env ? std::strtoull(sz_env, nullptr, 10) << 20 : 0;
    }();
    if (s_cb_forced_budget != 0 && (cb_budget == 0 || s_cb_forced_budget < cb_budget)) {
        cb_budget = s_cb_forced_budget;
        sz_source = "PS_GC_BUDGET_MB";
    }
    if (cb_budget == 0) {
        // A driver reporting no budget keeps the last marks rather than collecting everything.
        ++m_c_gc_zero_budgets;
        if ((m_c_gc_zero_budgets & (m_c_gc_zero_budgets - 1)) == 0) {
            std::printf("Texture cache: the driver reports a VRAM budget of 0 (%s, %llu times); "
                        "marks kept at collect %llu, pressure %llu, critical %llu MiB\n",
                        sz_source, (unsigned long long)m_c_gc_zero_budgets,
                        (unsigned long long)(trigger_gc_memory >> 20),
                        (unsigned long long)(pressure_gc_memory >> 20),
                        (unsigned long long)(critical_gc_memory >> 20));
        }
        return;
    }
    // Fractions of one budget, all unsigned and none above it: absolute floors next to percentages
    // overflowed below 2 GB (d0b055e238) and left pressure and critical equal to the budget below
    // ~3 GB (#1245), so the collector only went aggressive at 100 %. Critical stays one residency
    // block (64 MiB) over pressure so that the aggressive pass has room to act before the budget.
    static constexpr u64 CB_MARK_SPACING = 64_MB;
    m_cb_gc_budget = cb_budget;
    trigger_gc_memory = cb_budget / 100 * 70;
    pressure_gc_memory = cb_budget / 100 * 85;
    critical_gc_memory =
        std::min(std::max(cb_budget / 100 * 95, pressure_gc_memory + CB_MARK_SPACING), cb_budget);
    const u64 cb_change = cb_budget > m_cb_gc_budget_logged ? cb_budget - m_cb_gc_budget_logged
                                                            : m_cb_gc_budget_logged - cb_budget;
    if (m_cb_gc_budget_logged != 0 && cb_change * 20 <= m_cb_gc_budget_logged) {
        return;
    }
    // psport: a player's log tells where eviction starts on that card (Supermedo 4009083499).
    std::printf("Texture cache: VRAM budget %llu MiB (%s, was %llu); marks: collect %llu, pressure "
                "%llu, critical %llu MiB; usage %llu MiB; %llu collector passes since the last "
                "such line\n",
                (unsigned long long)(cb_budget >> 20), sz_source,
                (unsigned long long)(m_cb_gc_budget_logged >> 20),
                (unsigned long long)(trigger_gc_memory >> 20),
                (unsigned long long)(pressure_gc_memory >> 20),
                (unsigned long long)(critical_gc_memory >> 20),
                (unsigned long long)(total_used_memory >> 20),
                (unsigned long long)m_c_gc_passes_unlogged);
    m_cb_gc_budget_logged = cb_budget;
    m_c_gc_passes_unlogged = 0;
}

TextureCache::~TextureCache() = default;

std::string TextureCache::DescribeImagesIn(VAddr addr, u64 size) {
    std::unique_lock lock{mutex, std::try_to_lock}; // the caller may hold it already
    if (!lock.owns_lock()) {
        return " [images: not looked up]";
    }
    std::string out;
    int shown = 0;
    ForEachImageInRegion(addr, size, [&](ImageId, Image& image) {
        if (shown++ < 3) {
            out += fmt::format(" [image {:#x}+{:#x} {}x{} fmt {} tile {}{}{}]", image.info.guest_address,
                               image.info.guest_size, image.info.size.width,
                               image.info.size.height, u32(image.info.pixel_format),
                               u32(image.info.tile_mode), image.usage.render_target ? " RT" : "",
                               True(image.flags & ImageFlagBits::GpuModified) ? " gpu" : "");
        }
    });
    if (shown > 3) {
        out += fmt::format(" +{} more", shown - 3);
    }
    return out;
}

void TextureCache::ProcessDownloadImages() {
    // psport: called for every fence (~450 a frame): the lock only when something is queued.
    if (!downloads_queued.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock lk{download_images_mutex};
    downloads_queued.store(false, std::memory_order_relaxed);
    for (const ImageId image_id : download_images) {
        // psport: tiled images wider than 8 texels land at a later fence once the GPU is done,
        // since a Finish here would stall the frame after every write of such a target.
        const ImageInfo& info = slot_images[image_id].info;
        DownloadImageMemory(image_id, !info.props.is_tiled || info.size.width <= 8);
    }
    download_images.clear();
    LandTiledReadbacks();
    if (!m_tiled_readbacks.empty()) {
        downloads_queued.store(true, std::memory_order_relaxed);
    }
}

bool TextureCache::ShouldReadBackOnWrite(const Image& image) const {
    if (!image.info.props.is_tiled || image.info.size.width <= 8) {
        return readback_linear_images;
    }
    // psport: a tiled target costs a tiling dispatch and a copy over the bus per write, so only
    // small ones the CPU may read (readback and query targets) go back; full-screen targets
    // (about 8 MiB at 1080p and 32 bits) would cost that every frame for data no CPU reads.
    if (image.info.guest_size > m_cb_tiled_readback_limit) {
        PsStats::g_c_tiled_readbacks_over_bound.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

bool TextureCache::DownloadTiledImageMemory(Image& image, bool sync) {
    const ImageInfo& info = image.info;
    if (!tile_manager.HasTiler(info)) {
        PsStats::g_c_tiled_readbacks_untileable.fetch_add(1, std::memory_order_relaxed);
        if (False(image.flags & ImageFlagBits::TilerMissing)) {
            image.flags |= ImageFlagBits::TilerMissing;
            LOG_WARNING(Render_Vulkan,
                        "Tiled image {:#x} {}x{} tile mode {} ({}), {} bits, has no tiler: not "
                        "written back to the game's memory",
                        info.guest_address, info.size.width, info.size.height,
                        magic_enum::enum_name(info.tile_mode), u32(info.tile_mode), info.num_bits);
        }
        return false;
    }
    if (info.guest_address == 0) {
        return true;
    }
    boost::container::small_vector<vk::BufferImageCopy, 8> copies;
    for (u32 mip = 0; mip < info.resources.levels; ++mip) {
        const auto& mip_info = info.mips_layout[mip];
        if (mip_info.offset + mip_info.size > info.guest_size) {
            break;
        }
        copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {std::max(info.size.width >> mip, 1u),
                            std::max(info.size.height >> mip, 1u),
                            std::max(info.size.depth >> mip, 1u)},
        });
    }
    if (copies.empty()) {
        return true;
    }
    // As the linear path: the arena first, so that bindings over this memory read the image in
    // stream order; where it is the game's memory nothing else is needed.
    auto arena_copies = copies;
    const auto [arena, off_arena] =
        buffer_cache.ObtainBuffer(info.guest_address, info.guest_size, true);
    if (!arena ||
        !tile_manager.TileImage(image, arena_copies, arena, off_arena,
                                buffer_cache.IsHostMemory(arena, info.guest_address, info.guest_size))) {
        LOG_ERROR_COUNTED(Render_Vulkan, "Tiled image at {:#x} not written back to its memory",
                          info.guest_address);
        return true;
    }
    PsStats::g_c_tiled_readbacks.fetch_add(1, std::memory_order_relaxed);
    PsStats::g_cb_tiled_readback.fetch_add(info.guest_size, std::memory_order_relaxed);
    if (buffer_cache.IsInPlace(info.guest_address, info.guest_size)) {
        return true;
    }
    const auto download =
        runtime.GetStagingPool().Request(info.guest_size, MemoryType::HostCached, 16, true);
    if (!download.buffer) {
        LOG_ERROR_COUNTED(Render_Vulkan, "Tiled image at {:#x} not copied to the game's memory: "
                          "no staging memory", info.guest_address);
        return true;
    }
    if (!tile_manager.TileImage(image, copies, download.buffer, download.offset, true)) {
        runtime.GetStagingPool().FreeDeferred(download);
        return true;
    }
    m_tiled_readbacks.push_back({download, info.guest_address, info.guest_size,
                                 scheduler.CurrentTick()});
    if (sync) {
        scheduler.Finish();
        LandTiledReadbacks();
    }
    return true;
}

void TextureCache::LandTiledReadbacks() {
    while (!m_tiled_readbacks.empty() && scheduler.IsFree(m_tiled_readbacks.front().tick)) {
        const TiledReadback readback = m_tiled_readbacks.front();
        m_tiled_readbacks.pop_front();
        readback.download.Invalidate();
        PsFreeCheck::Check(readback.va_image, readback.cb_image, readback.download.mapped,
                           PsFreeCheck::ImageDownload);
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(readback.va_image),
                                                  readback.download.mapped, readback.cb_image);
        buffer_cache.InvalidateMemory(readback.va_image, readback.cb_image, true);
        runtime.GetStagingPool().FreeDeferred(readback.download);
    }
}

void TextureCache::DownloadImageMemory(ImageId image_id, bool sync) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified) || !image.IsAllocated()) {
        return;
    }
    // Tiled images at most 8 texels wide were copied back linearly before a tiler was used here;
    // with none for their mode they still are.
    if (image.info.props.is_tiled &&
        (DownloadTiledImageMemory(image, sync) || image.info.size.width > 8)) {
        return;
    }
    const u32 download_size = image.info.pitch * image.info.size.height * image.info.size.depth *
                              image.info.resources.layers * (image.info.num_bits / 8);
    if (download_size > image.info.guest_size) {
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Image download of {:#x} bytes exceeds its guest size {:#x} at {:#x}, "
                          "skipped",
                          download_size, image.info.guest_size, image.info.guest_address);
        return;
    }
    vk::BufferImageCopy image_copy = {
        .bufferOffset = 0,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    // psport: the GPU copies the image into the game's memory itself, in stream
    // order: before the fences that follow, no wait here and no CPU copy afterwards.
    // Where the memory has a VRAM copy the GPU copies into that copy as well: buffers bound over
    // it read the image's data in stream order (issue #122: motion blur read a render target as a
    // buffer, 0x104ff00000, from a VRAM copy refreshed only once the CPU copy below landed, frames
    // later: the frame smeared while the camera turned). The game's memory still gets it below.
    if (image.info.guest_address != 0) {
        const auto [arena, offset] =
            buffer_cache.ObtainBuffer(image.info.guest_address, download_size, true);
        image_copy.bufferOffset = offset;
        runtime.DownloadImage(&image, arena, std::span{&image_copy, 1});
        if (buffer_cache.IsInPlace(image.info.guest_address, download_size)) {
            return;
        }
    }
    const auto download =
        runtime.GetStagingPool().Request(download_size, MemoryType::HostCached, 16, !sync);
    if (!download.buffer) {
        LOG_ERROR_COUNTED(Render_Vulkan, "Image at {:#x} not copied to the game's memory: no "
                          "staging memory", image.info.guest_address);
        return;
    }
    const vk::BufferImageCopy image_download = {
        .bufferOffset = download.offset,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&image_download, 1});
    if (sync) {
        scheduler.Finish();
        download.Invalidate();
        PsFreeCheck::Check(image.info.guest_address, download_size, download.mapped,
                           PsFreeCheck::ImageDownload);
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(image.info.guest_address),
                                                  download.mapped, download_size);
        // psport: synchronous downloads run on the GPU command thread or the draw recording
        // thread; a readback queued to the command thread from either never ran (deadlock).
        buffer_cache.InvalidateMemory(image.info.guest_address, download_size, true);
    } else {
        scheduler.DeferPriorityOperation(
            [this, device_addr = image.info.guest_address, download, download_size] {
                download.Invalidate();
                PsFreeCheck::Check(device_addr, download_size, download.mapped,
                                   PsFreeCheck::ImageDownload);
                Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(device_addr),
                                                          download.mapped, download_size);
                buffer_cache.InvalidateMemory(device_addr, download_size);
                runtime.GetStagingPool().FreeDeferred(download);
            });
    }
}

// psport: marking and refresh hash the same range, since they hashed the whole image and its
// first 8x8 pixels: the first check never matched, and a CPU write past those pixels went unseen.
// Such an image fits in one or two pages, so hashing it whole is cheap.
u64 TextureCache::MaybeDirtyHash(const Image& image) {
    return XXH3_64bits(std::bit_cast<const u8*>(image.info.guest_address), image.info.guest_size);
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.hash == 0) {
        image.hash = MaybeDirtyHash(image);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size) {
    std::scoped_lock lock{mutex};
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);
    ForEachImageInRegion(pages_start, pages_end - pages_start, [&](ImageId image_id, Image& image) {
        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            image.flags |= ImageFlagBits::CpuDirty;
            PageManager::NoteImageFault(image.info.guest_address, image.info.guest_size,
                                        image.info.size.width, image.info.size.height,
                                        u32(image.info.pixel_format), u32(image.info.tile_mode));
            UntrackImage(image_id);
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    });
}

// psport PS_IMAGE_WATCH=addr (diagnostics): how the image at that address is used (first 300).
void TextureCache::WatchImage(const Image& image, const char* what) {
    static const u64 watched = [] {
        const char* env = std::getenv("PS_IMAGE_WATCH");
        return env ? std::strtoull(env, nullptr, 0) : 0ull;
    }();
    if (!watched || image.info.guest_address != watched) {
        return;
    }
    static std::atomic<u32> printed{0};
    if (printed.fetch_add(1) < 300) {
        std::printf("Image watch %#llx: %s, flags %#x\n", (unsigned long long)watched, what,
                    u32(image.flags));
    }
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size, bool is_whole_image_only) {
    std::scoped_lock lock{mutex};
    // psport: only images starting at `address` or right after one marked here are affected (the
    // chroma planes after a luma plane), so the images over each start's first byte are all there
    // is to look at (the whole range was walked for every GPU write binding).
    const VAddr end = address + max_size;
    VAddr next = address;
    while (next < end) {
        VAddr next_end = 0;
        ForEachImageInRegion(next, 1, [&](ImageId image_id, Image& image) {
            static const bool log = std::getenv("PS_IMAGE_SYNC_LOG") != nullptr;
            if (log) {
                static std::atomic<u32> printed{0};
                if (printed.fetch_add(1) < 200) {
                    std::printf("Image sync: GPU write %#llx+%#llx over image %#llx %ux%u fmt %u flags %#x%s\n",
                                (unsigned long long)address, (unsigned long long)max_size,
                                (unsigned long long)image.info.guest_address, image.info.size.width,
                                image.info.size.height, u32(image.info.pixel_format), u32(image.flags),
                                image.info.guest_address == next ? "" : " (not at its start: kept)");
                }
            }
            if (image.info.guest_address != next ||
                (is_whole_image_only && image.info.guest_size > end - next)) {
                return;
            }
            // Ensure image is reuploaded when accessed again.
            WatchImage(image, "GPU write (marked for refresh)");
            image.flags |= ImageFlagBits::GpuDirty;
            next_end = std::max<VAddr>(next_end, next + image.info.guest_size);
        });
        next = next_end > next ? next_end : end;
    }
}

bool TextureCache::SyncsGpuWriteOverlap() {
    static const bool is_enabled = [] {
        const char* env = std::getenv("PS_GPU_WRITE_OVERLAP");
        const bool is_set = env && env[0] == '1';
        if (is_set) {
            std::printf("GPU: shader writes reach every image over their memory, images holding "
                        "texels their memory lacks written back first (PS_GPU_WRITE_OVERLAP=1)\n");
        }
        return is_set;
    }();
    return is_enabled;
}

void TextureCache::WriteBackImagesUnder(VAddr address, size_t size) {
    boost::container::small_vector<std::pair<VAddr, u32>, 4> images;
    {
        std::scoped_lock lock{mutex};
        ForEachImageInRegion(address, size, [&](ImageId, Image& image) {
            if (image.SafeToDownload()) {
                images.emplace_back(image.info.guest_address, image.info.guest_size);
            }
        });
    }
    // Outside the lock, since the buffer cache looks the image up again through this cache.
    for (const auto [va_image, cb_image] : images) {
        if (!buffer_cache.WriteBackImage(va_image, cb_image)) {
            LOG_ERROR_COUNTED(Render_Vulkan,
                              "GPU write {:#x}+{:#x}: image {:#x}+{:#x} not written back to memory, its "
                              "reload drops the texels only it held",
                              address, size, va_image, cb_image);
        }
    }
}

void TextureCache::InvalidateImagesUnder(VAddr address, size_t size) {
    std::scoped_lock lock{mutex};
    ForEachImageInRegion(address, size, [&](ImageId, Image& image) {
        WatchImage(image, "GPU write over its memory (marked for refresh)");
        image.flags |= ImageFlagBits::GpuDirty;
    });
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    std::scoped_lock lk{mutex};

    ImageIds deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        FreeImage(id);
    }
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    bool recreate = !cache_image.info.resources.Contains(requested_info.resources);

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        if (requested_info.props.is_depth) [[unlikely]] {
            LOG_ERROR_COUNTED(Render_Vulkan,
                              "Render target at {:#x} requested with a depth format, resolved as a "
                              "color target",
                              requested_info.guest_address);
        }
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        auto new_info = requested_info;
        new_info.resources = std::max(requested_info.resources, cache_image.info.resources);
        new_info.UpdateSize();
        const auto new_image_id = CreateImage(new_info, false);
        RegisterImage(new_image_id);

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        auto& old_image = slot_images[cache_image_id];
        new_image.usage = old_image.usage;
        if (new_info.num_samples == 1 &&
            (new_info.resources.layers > old_image.info.resources.layers ||
             new_info.resources.levels > old_image.info.resources.levels)) {
            RefreshImage(new_image);
        }
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        runtime.CopyColorAndDepth(&old_image, &new_image);

        // Free the cache image.
        FreeImage(cache_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NumFramesBeforeRemoval;

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool guest_size_only =
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || guest_size_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            !cache_image.info.resources.Contains(image_info.resources)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Enhanced debug logging for unreachable case
        // Calculate expected size based on format and dimensions
        u64 expected_size =
            (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
             static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
        LOG_ERROR_COUNTED(Render_Vulkan,
                  "Unresolvable image overlap with equal memory address, a new image replaces "
                  "the cached one:\n"
                  "=== OLD IMAGE (cached) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  Last accessed:  tick {}\n"
                  "  Safe to delete: {}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== NEW IMAGE (requested) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== COMPARISON ===\n"
                  "  Same format:           {}\n"
                  "  Same type:             {}\n"
                  "  Same tile mode:        {}\n"
                  "  Same block size:       {}\n"
                  "  Same BlockDim:         {}\n"
                  "  Same pitch:            {}\n"
                  "  Same pow2:             {}\n"
                  "  Same alt tile:         {}\n"
                  "  Old resources <= new:  {} (old: {}, new: {})\n"
                  "  Old size <= new size:  {}\n"
                  "  Expected size (calc):  {} bytes\n"
                  "  Size ratio (new/expected): {:.2f}x\n"
                  "  Size ratio (new/old):  {:.2f}x\n"
                  "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  Merged image ID:       {}\n"
                  "  Binding type:          {}\n"
                  "  Current tick:          {}\n"
                  "  Age (ticks since last access): {}",

                  // Old image details
                  cache_image.info.guest_address, cache_image.info.guest_size,
                  vk::to_string(cache_image.info.pixel_format),
                  static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                  cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                  cache_image.info.resources.levels, cache_image.info.resources.layers,
                  cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                  cache_image.info.num_bits, +cache_image.info.props.is_block,
                  cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                  bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                  // New image details
                  image_info.guest_address, image_info.guest_size,
                  vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                  image_info.size.width, image_info.size.height, image_info.size.depth,
                  image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                  image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                  image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                  bool(image_info.props.is_pow2), image_info.alt_tile,

                  // Comparison
                  (image_info.pixel_format == cache_image.info.pixel_format),
                  (image_info.type == cache_image.info.type),
                  (image_info.tile_mode == cache_image.info.tile_mode),
                  (image_info.num_bits == cache_image.info.num_bits),
                  (image_info.BlockDim() == cache_image.info.BlockDim()),
                  (image_info.pitch == cache_image.info.pitch),
                  (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                  (image_info.alt_tile == cache_image.info.alt_tile),
                  (cache_image.info.resources <= image_info.resources),
                  cache_image.info.resources.levels, image_info.resources.levels,
                  (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                  // Size ratios
                  static_cast<double>(image_info.guest_size) / expected_size,
                  static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                  // Difference between actual and expected sizes with percentages
                  static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                  static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                  merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                  scheduler.CurrentTick() - cache_image.tick_accessed_last);

        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }
        return {merged_image_id, -1, -1};
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                // We have a larger image created and a separate one, representing a subres of it
                // bound as render target. In this case we need to rebind render target.
                if (cache_image.binding.is_target) {
                    cache_image.binding.needs_rebind = 1u;
                    if (merged_image_id) {
                        GetImage(merged_image_id).binding.is_target = 1u;
                    }

                    FreeImage(cache_image_id);
                    return {merged_image_id, -1, -1};
                }

                // If we don't have an allocated image, we create one here
                // Otherwise it's later created from guest memory and the GPU data is lost
                // And reads/writes go to different images.
                if (!merged_image_id) {
                    merged_image_id = CreateImage(image_info, false);
                    RegisterImage(merged_image_id);
                    RefreshImage(slot_images[merged_image_id]);
                    TrackImage(merged_image_id);
                }
                auto& merged_image = slot_images[merged_image_id];
                runtime.CopyMip(&slot_images[cache_image_id], &merged_image, mip, slice);
                FreeImage(cache_image_id);
            }
        }
    }

    return {merged_image_id, -1, -1};
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    const auto new_image_id = CreateImage(info, false);
    RegisterImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    // Only carry over the old contents when they hold GPU-written data that guest memory lacks.
    // A CPU-dirty source is stale (e.g. a streamed texture rewritten in a reused pool slot);
    // copying it would overwrite the fresh upload with old data.
    RefreshImage(new_image);
    if (src_image.SafeToDownload()) {
        runtime.CopyImage(&src_image, &new_image);
    }

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    FreeImage(image_id);
    TrackImage(new_image_id);
    return new_image_id;
}

// psport: an overlap can resolve to an image with fewer mips or layers than the descriptor asks
// for (another format or size at the same address, or a constant mip index moved the base), and a
// view past the image is invalid and its transitions fall outside it (Supermedo d259c2f595).
static void ClampViewRange(ImageViewInfo& view_info, const Image& image) {
    auto& range = view_info.range;
    const u32 c_levels = std::max(image.info.resources.levels, 1u);
    const u32 c_layers = std::max(image.info.resources.layers, 1u);
    if (range.base.level + range.extent.levels <= c_levels &&
        range.base.layer + range.extent.layers <= c_layers) {
        return;
    }
    LOG_ERROR_COUNTED(Render_Vulkan,
                      "View of mips {}+{} layers {}+{} clamped to image {:#x} ({} mips, {} layers, "
                      "{})",
                      range.base.level, range.extent.levels, range.base.layer, range.extent.layers,
                      image.info.guest_address, c_levels, c_layers,
                      vk::to_string(image.info.pixel_format));
    range.base.level = std::min(range.base.level, c_levels - 1);
    range.base.layer = std::min(range.base.layer, c_layers - 1);
    range.extent.levels = std::clamp(range.extent.levels, 1u, c_levels - range.base.level);
    range.extent.layers = std::clamp(range.extent.layers, 1u, c_layers - range.base.layer);
}

extern "C" void runtime_calls_add_summary(void (*pfn_summary)(char* sz_out, std::size_t cb_out));

namespace {

// psport: a depth surface read as a texture (soft particles, fog, water thickness, SSAO): the T#
// aliases the depth target's memory with a colour format (R32_FLOAT, R16_UNORM) and, often, a depth
// tile mode. The depth lives only in the GPU's image, so any image but the depth image itself
// (a view of its depth aspect) holds stale data. Counted per resolution, not per draw: the binding
// and texture-set memos reuse a resolution until an image is registered or unregistered.
// The stencil plane has its own base (DB_STENCIL_READ_BASE) and is read as an 8-bit uint T# with
// a depth tile mode; it lives only in the depth image's stencil aspect.
// A colour-tiled T# at another base that only overlaps a depth image's memory is not a depth read:
// it is a colour target sharing a pool with the depth surface, and its own image is the right one.
struct DepthSurfaceReads {
    std::atomic<u64> c_live{0};          ///< resolved to the depth image (depth-aspect view)
    std::atomic<u64> c_stencil{0};       ///< resolved to the depth image (stencil-aspect view)
    std::atomic<u64> c_other_image{0};   ///< a depth image overlapped, another image was bound
    std::atomic<u64> c_shared_memory{0}; ///< colour-tiled T# at another base over a depth image
    std::atomic<u64> c_guest_memory{0};  ///< depth-tiled T#, no depth image: made from guest memory
    std::atomic<u64> c_cached_color{0};  ///< depth-tiled T#, no depth image: a colour image
    std::atomic<u32> c_printed{0};
};
DepthSurfaceReads s_depth_reads;

struct DepthSurfaceAlias {
    VAddr va_image = 0;
    u32 width = 0;
    u32 height = 0;
    vk::Format format = vk::Format::eUndefined;
    bool is_gpu_written = false;
    bool is_found = false;
};

void SummarizeDepthSurfaceReads(char* sz_out, std::size_t cb_out) {
    std::snprintf(
        sz_out, cb_out,
        "Texture cache: depth surfaces read as textures: %llu resolutions to the live depth image, "
        "%llu bound to the live stencil plane, %llu to another image over a depth image, %llu "
        "depth-tiled reads made from guest memory and %llu bound to a colour image, without a "
        "depth image; %llu colour textures sharing memory with a depth image\n",
        (unsigned long long)s_depth_reads.c_live.load(std::memory_order_relaxed),
        (unsigned long long)s_depth_reads.c_stencil.load(std::memory_order_relaxed),
        (unsigned long long)s_depth_reads.c_other_image.load(std::memory_order_relaxed),
        (unsigned long long)s_depth_reads.c_guest_memory.load(std::memory_order_relaxed),
        (unsigned long long)s_depth_reads.c_cached_color.load(std::memory_order_relaxed),
        (unsigned long long)s_depth_reads.c_shared_memory.load(std::memory_order_relaxed));
}

bool IsDepthTileMode(AmdGpu::TileMode tile_mode) {
    return tile_mode <= AmdGpu::TileMode::Depth2DThinPrt1K;
}

void NoteDepthSurfaceRead(const ImageInfo& info, TextureCache::BindingType binding,
                          const DepthSurfaceAlias& depth, const Image& image, bool is_created,
                          bool is_stencil_plane) {
    static const bool s_is_registered = [] {
        runtime_calls_add_summary(&SummarizeDepthSurfaceReads);
        return true;
    }();
    (void)s_is_registered;
    const char* sz_outcome;
    u64 c_outcome;
    if (is_stencil_plane) {
        sz_outcome = "bound to the live stencil plane";
        c_outcome = s_depth_reads.c_stencil.fetch_add(1, std::memory_order_relaxed) + 1;
    } else if (image.info.props.is_depth) {
        sz_outcome = "live depth image";
        c_outcome = s_depth_reads.c_live.fetch_add(1, std::memory_order_relaxed) + 1;
    } else if (depth.is_found && info.guest_address != depth.va_image &&
               !IsDepthTileMode(info.tile_mode)) {
        sz_outcome = "colour texture sharing memory with a depth image";
        c_outcome = s_depth_reads.c_shared_memory.fetch_add(1, std::memory_order_relaxed) + 1;
    } else if (depth.is_found) {
        sz_outcome = "another image, stale";
        c_outcome = s_depth_reads.c_other_image.fetch_add(1, std::memory_order_relaxed) + 1;
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Depth surface {:#x} read as a texture through another image {:#x} ({}): "
                          "it does not hold the depth the GPU wrote",
                          depth.va_image, image.info.guest_address,
                          vk::to_string(image.info.pixel_format));
    } else if (is_created) {
        sz_outcome = "new image from guest memory, stale";
        c_outcome = s_depth_reads.c_guest_memory.fetch_add(1, std::memory_order_relaxed) + 1;
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Depth-tiled texture {:#x} ({}) without a depth image: made from guest "
                          "memory, which never holds a depth the GPU wrote",
                          info.guest_address, vk::to_string(info.pixel_format));
    } else {
        sz_outcome = "colour image without a depth image";
        c_outcome = s_depth_reads.c_cached_color.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    const bool is_first = s_depth_reads.c_printed.fetch_add(1, std::memory_order_relaxed) < 32;
    if (!is_first && (c_outcome & (c_outcome - 1)) != 0) {
        return;
    }
    std::printf("Texture cache: depth surface read as a %s, %s (%llu so far): T# %#llx %ux%u %s "
                "tile %u mips %u layers %u; depth image %#llx %ux%u %s%s; bound %#llx %ux%u "
                "%s%s%s\n",
                binding == TextureCache::BindingType::Storage ? "storage image" : "texture",
                sz_outcome, (unsigned long long)c_outcome,
                (unsigned long long)info.guest_address, info.size.width, info.size.height,
                vk::to_string(info.pixel_format).c_str(), u32(info.tile_mode),
                info.resources.levels, info.resources.layers, (unsigned long long)depth.va_image,
                depth.width, depth.height, vk::to_string(depth.format).c_str(),
                !depth.is_found        ? " (none)"
                : depth.is_gpu_written ? " (GPU-written)"
                                       : " (not GPU-written)",
                (unsigned long long)image.info.guest_address, image.info.size.width,
                image.info.size.height, vk::to_string(image.info.pixel_format).c_str(),
                True(image.flags & ImageFlagBits::GpuModified) ? " (GPU-written)" : "",
                is_created ? " (new)" : "");
}

} // namespace

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const auto& info = desc.info;
    if (info.guest_address == 0) [[unlikely]] {
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Image {}x{} at guest address 0 not created: the draw, copy or flip "
                          "that uses it is skipped",
                          info.size.width, info.size.height);
        return {};
    }

    std::scoped_lock lock{mutex};

    u64 key_hash = info.guest_address ^ info.guest_size << 17 ^ u64(info.pixel_format) << 40 ^
                   u64(info.size.width) << 24 ^ info.size.height ^ u64(desc.type) << 58 ^
                   u64(exact_fmt) << 63;
    key_hash = (key_hash ^ key_hash >> 33) * 0xFF51AFD7ED558CCDull;
    key_hash = (key_hash ^ key_hash >> 33) * 0xC4CEB9FE1A85EC53ull;
    key_hash ^= key_hash >> 33;
    auto& cached = find_image_cache[key_hash % find_image_cache.size()];
    // An exact match stays valid while that image is registered with the same description;
    // resolved overlaps (views into other images) only until any image registration changes.
    const auto still_exact = [&] {
        if (cached.view_mip >= 0 || cached.view_slice >= 0 || !cached.image_id) {
            return false;
        }
        const Image& image = slot_images[cached.image_id];
        return True(image.flags & ImageFlagBits::Registered) &&
               image.info.guest_address == info.guest_address &&
               image.info.guest_size == info.guest_size && image.info.size == info.size &&
               image.info.pixel_format == info.pixel_format;
    };
    if ((cached.generation == registry_generation.load(std::memory_order_relaxed) || still_exact()) &&
        cached.address == info.guest_address &&
        cached.size == info.guest_size && cached.extent == info.size &&
        cached.format == info.pixel_format && cached.type == info.type &&
        cached.exact_fmt == exact_fmt && cached.binding == desc.type &&
        cached.levels == info.resources.levels && cached.layers == info.resources.layers &&
        !PsToggle::Disabled(PsToggle::FindImageCache)) {
        Image& image = slot_images[cached.image_id];
        image.tick_accessed_last = scheduler.CurrentTick();
        TouchImage(image);
        if (cached.view_mip > 0) {
            desc.view_info.range.base.level = cached.view_mip;
        }
        if (cached.view_slice > 0) {
            desc.view_info.range.base.layer = cached.view_slice;
        }
        ClampViewRange(desc.view_info, image);
        return cached.image_id;
    }
    PsNativeProbe::Note(PsNativeProbe::MemoMiss);

    ImageIds image_ids;
    ForEachImageInRegion(info.guest_address, info.guest_size,
                         [&](ImageId image_id, Image& image) { image_ids.push_back(image_id); });

    const bool is_texture_read =
        desc.type == BindingType::Texture || desc.type == BindingType::Storage;
    DepthSurfaceAlias depth_alias{};
    if (is_texture_read) {
        for (const auto& cache_id : image_ids) {
            const Image& cache_image = slot_images[cache_id];
            if (cache_image.info.props.is_depth) {
                depth_alias = {
                    .va_image = cache_image.info.guest_address,
                    .width = cache_image.info.size.width,
                    .height = cache_image.info.size.height,
                    .format = cache_image.info.pixel_format,
                    .is_gpu_written = True(cache_image.flags & ImageFlagBits::GpuModified),
                    .is_found = true,
                };
                break;
            }
        }
    }

    ImageId image_id{};

    // psport: a uint 8-bit T# at the stencil base of a depth image (linked by AssociateStencil)
    // reads that image's stencil aspect (ImageView); a colour image there would be made from guest
    // memory, where the stencil the GPU wrote never lands.
    bool is_stencil_plane = false;
    if (desc.type == BindingType::Texture &&
        (info.pixel_format == vk::Format::eR8Uint || info.pixel_format == vk::Format::eS8Uint)) {
        for (const auto& cache_id : image_ids) {
            Image& cache_image = slot_images[cache_id];
            if (cache_image.info.guest_address != info.guest_address) {
                continue;
            }
            const ImageId depth_id = GetAssociatedDepth(cache_image);
            if (!depth_id) {
                continue;
            }
            const Image& depth_image = slot_images[depth_id];
            if (!depth_image.info.props.has_stencil || depth_image.info.num_samples != 1 ||
                depth_image.info.size.width != info.size.width ||
                depth_image.info.size.height != info.size.height ||
                !depth_image.info.resources.Contains(info.resources)) {
                continue;
            }
            image_id = depth_id;
            is_stencil_plane = true;
            depth_alias = {
                .va_image = depth_image.info.guest_address,
                .width = depth_image.info.size.width,
                .height = depth_image.info.size.height,
                .format = depth_image.info.pixel_format,
                .is_gpu_written = True(depth_image.flags & ImageFlagBits::GpuModified),
                .is_found = true,
            };
            break;
        }
    }

    // Check for a perfect match first
    for (const auto& cache_id : image_ids) {
        if (is_stencil_plane) {
            break;
        }
        auto& cache_image = slot_images[cache_id];
        if (cache_image.info.guest_address != info.guest_address) {
            continue;
        }
        if (cache_image.info.guest_size != info.guest_size) {
            continue;
        }
        if (cache_image.info.size != info.size) {
            continue;
        }
        if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
            (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            continue;
        }
        if (exact_fmt && info.pixel_format != cache_image.info.pixel_format) {
            continue;
        }
        image_id = cache_id;
    }

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        for (const auto& cache_id : image_ids) {
            view_mip = -1;
            view_slice = -1;

            const auto& merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                image_id = overlap_image_id;
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (!image_resolved.info.resources.Contains(info.resources)) {
            // The image was clearly picked up wrong.
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
    }
    // Create and register a new image
    const bool is_created = !image_id;
    if (!image_id) {
        image_id = CreateImage(info, true);
        RegisterImage(image_id);
    }

    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);
    if (is_texture_read && (depth_alias.is_found || IsDepthTileMode(info.tile_mode))) {
        // A colour image linked to a depth image is redirected to it where it is bound.
        is_stencil_plane |= !image.info.props.is_depth && GetAssociatedDepth(image);
        NoteDepthSurfaceRead(info, desc.type, depth_alias, image, is_created, is_stencil_plane);
    }

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }
    ClampViewRange(desc.view_info, image);

    cached = FindImageCacheEntry{
        .address = info.guest_address,
        .size = info.guest_size,
        .extent = info.size,
        .format = info.pixel_format,
        .type = info.type,
        .exact_fmt = exact_fmt,
        .binding = desc.type,
        .levels = info.resources.levels,
        .layers = info.resources.layers,
        .generation = registry_generation.load(std::memory_order_relaxed),
        .image_id = image_id,
        .view_mip = view_mip,
        .view_slice = view_slice,
    };
    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    ImageIds image_ids;
    ForEachImageInRegion(address, size, [&](ImageId image_id, Image& image) {
        if (image.info.guest_address != address) {
            return;
        }
        if (ensure_valid && !image.SafeToDownload()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc, ViewMemo* memo,
                                     bool refresh) {
    Image& image = slot_images[image_id];
    WatchImage(image, refresh ? "texture (refresh)" : "texture (no refresh)");
    if (desc.type == BindingType::Storage) {
        image.flags |= ImageFlagBits::GpuModified;
        image.gpu_write_tick = scheduler.CurrentTick();
        if (image.info.guest_address != 0 && ShouldReadBackOnWrite(image)) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
            downloads_queued.store(true, std::memory_order_release);
        }
    }
    if (refresh) {
        UpdateImage(image_id);
    }
    if (memo && !PsToggle::Disabled(PsToggle::TextureViewMemo)) {
        if (memo->image_id == image_id && memo->backing == image.backing && memo->view_id) {
            return slot_image_views[memo->view_id];
        }
        PsNativeProbe::Note(PsNativeProbe::MemoMiss);
        ImageView& view = image.FindView(desc.view_info);
        const auto& ids = image.backing->image_view_ids;
        const u32 last = image.backing->last_view;
        memo->image_id = image_id;
        memo->backing = image.backing;
        memo->view_id = last < ids.size() && &slot_image_views[ids[last]] == &view ? ids[last]
                                                                                    : ids.back();
        return view;
    }
    return image.FindView(desc.view_info);
}

void TextureCache::RegisterMeta(VAddr address, MetaDataInfo info) {
    const auto it = surface_metas.find(address);
    if (it == surface_metas.end()) {
        surface_metas.emplace(address, info);
        return;
    }

    auto& registered = it.value();
    if (registered.type != info.type || registered.owner_uid != info.owner_uid) {
        registered = info;
        return;
    }

    // Preserve the current clear state when the same render target is rebound.
    registered.owner_id = info.owner_id;
    registered.num_samples = info.num_samples;
}

void TextureCache::UnregisterMeta(VAddr address, u64 owner_uid) {
    const auto it = surface_metas.find(address);
    if (it != surface_metas.end() && it->second.owner_uid == owner_uid) {
        surface_metas.erase(it);
    }
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    WatchImage(image, "render target");
    image.flags |= ImageFlagBits::GpuModified;
    image.gpu_write_tick = scheduler.CurrentTick();
    if (ShouldReadBackOnWrite(image)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
        downloads_queued.store(true, std::memory_order_release);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this color buffer
    const VAddr cmask_addr = desc.info.meta_info.cmask_addr;
    if (image.info.meta_info.cmask_addr != cmask_addr) {
        UnregisterMeta(image.info.meta_info.cmask_addr, image.image_uid);
        image.info.meta_info.cmask_addr = cmask_addr;
    }
    if (cmask_addr) {
        RegisterMeta(cmask_addr, MetaDataInfo{
                                     .type = MetaType::CMask,
                                     .owner_id = image_id,
                                     .owner_uid = image.image_uid,
                                     .num_samples = image.info.num_samples,
                                 });
    }

    const VAddr fmask_addr = desc.info.meta_info.fmask_addr;
    if (image.info.meta_info.fmask_addr != fmask_addr) {
        UnregisterMeta(image.info.meta_info.fmask_addr, image.image_uid);
        image.info.meta_info.fmask_addr = fmask_addr;
    }
    if (fmask_addr) {
        RegisterMeta(fmask_addr, MetaDataInfo{
                                     .type = MetaType::FMask,
                                     .owner_id = image_id,
                                     .owner_uid = image.image_uid,
                                     .num_samples = image.info.num_samples,
                                 });
    }

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    WatchImage(image, "depth target");
    image.flags |= ImageFlagBits::GpuModified;
    image.gpu_write_tick = scheduler.CurrentTick();
    image.usage.depth_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this depth buffer
    const VAddr htile_addr = desc.info.meta_info.htile_addr;
    if (image.info.meta_info.htile_addr != htile_addr) {
        UnregisterMeta(image.info.meta_info.htile_addr, image.image_uid);
        image.info.meta_info.htile_addr = htile_addr;
    }
    if (htile_addr) {
        RegisterMeta(htile_addr, MetaDataInfo{
                                     .type = MetaType::HTile,
                                     .owner_id = image_id,
                                     .owner_uid = image.image_uid,
                                     .num_samples = image.info.num_samples,
                                     .clear_mask = image.info.meta_info.htile_clear_mask,
                                 });
    }

    AssociateStencil(image_id, desc.info);

    return slot_images[image_id].FindView(desc.view_info, false);
}

void TextureCache::AssociateStencil(ImageId depth_id, const ImageInfo& depth_info) {
    if (depth_info.stencil_addr == 0 || !depth_info.props.has_stencil ||
        depth_info.stencil_size == 0 || depth_info.stencil_addr == depth_info.guest_address) {
        return;
    }
    const u64 depth_uid = slot_images[depth_id].image_uid;
    // psport: every stencil-compatible image at the base is linked, not the last one found, so
    // that a colour image made for a stencil read before this target was bound is redirected too.
    bool is_linked = false;
    ForEachImageInRegion(
        depth_info.stencil_addr, depth_info.stencil_size, [&](ImageId, Image& image) {
            if (image.info.guest_address != depth_info.stencil_addr) {
                return;
            }
            if (image.info.pixel_format == vk::Format::eUndefined ||
                Vulkan::LiverpoolToVK::IsFormatStencilCompatible(image.info.pixel_format)) {
                TouchImage(image);
                image.AssociateDepth(depth_id, depth_uid);
                is_linked = true;
            }
        });
    if (is_linked) {
        return;
    }
    ImageInfo info{};
    info.guest_address = depth_info.stencil_addr;
    info.guest_size = depth_info.stencil_size;
    info.size = depth_info.size;
    const ImageId stencil_id = CreateImage(info, false);
    RegisterImage(stencil_id);
    Image& stencil_image = slot_images[stencil_id];
    TouchImage(stencil_image);
    stencil_image.AssociateDepth(depth_id, depth_uid);
}

void TextureCache::RefreshImage(Image& image) {
    WatchImage(image, "refresh entered");
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }
    PsStats::Timer timer{PsStats::g_t_refresh};

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        const u64 hash = MaybeDirtyHash(image);
        if (image.hash == hash) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.hash = hash;
    }

    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;
    const bool is_gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
    const bool is_gpu_dirty = True(image.flags & ImageFlagBits::GpuDirty);
    static const bool sync_log = std::getenv("PS_IMAGE_SYNC_LOG") != nullptr;
    if (sync_log && is_gpu_dirty) {
        static std::atomic<u32> printed{0};
        if (printed.fetch_add(1) < 100) {
            std::printf("Image sync: refresh of %#llx (%ux%u) from memory the GPU wrote, flags %#x\n",
                        (unsigned long long)image.info.guest_address, image.info.size.width,
                        image.info.size.height, u32(image.flags));
        }
    }

    if (sync_log) {
        // PS_IMAGE_SYNC_LOG: the images refreshed most per 5 s (any reason), with their flags.
        struct Refreshes {
            u64 count = 0, bytes = 0;
            u32 width = 0, height = 0, format = 0, tiling = 0, flags = 0;
        };
        static std::mutex refresh_mutex;
        static std::unordered_map<VAddr, Refreshes> refreshes;
        static auto window_start = std::chrono::steady_clock::now();
        std::scoped_lock lk{refresh_mutex};
        auto& r = refreshes[image.info.guest_address];
        r = {r.count + 1,
             r.bytes + image.info.guest_size,
             image.info.size.width,
             image.info.size.height,
             u32(image.info.pixel_format),
             u32(image.info.tile_mode),
             r.flags | u32(image.flags)};
        if (const auto now = std::chrono::steady_clock::now();
            now - window_start >= std::chrono::seconds(5)) {
            std::vector<std::pair<VAddr, Refreshes>> top(refreshes.begin(), refreshes.end());
            std::ranges::sort(top, std::greater{}, [](const auto& e) { return e.second.bytes; });
            std::string text;
            for (size_t i = 0; i < std::min<size_t>(top.size(), 5); ++i) {
                const auto& [address, e] = top[i];
                text += fmt::format(" {:#x} {}x{} fmt {} tile {}: {}x {:.0f} MB flags {:#x};",
                                    address, e.width, e.height, e.format, e.tiling, e.count,
                                    e.bytes / 1e6, e.flags);
            }
            std::printf("Image refreshes (5 s, %zu images):%s\n", refreshes.size(), text.c_str());
            refreshes.clear();
            window_start = now;
        }
    }
    PsStats::g_cb_image_upload.fetch_add(image.info.guest_size, std::memory_order_relaxed);
    boost::container::small_vector<vk::BufferImageCopy, 14> image_copies;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];

        // Protect GPU modified resources from accidental CPU reuploads.
        // psport: every upload of such an image stores the hashes, a GpuDirty one too, so that
        // the first refresh after the GPU wrote it does not find stale hashes and upload
        // unchanged memory over the GPU's data (a 1x1 exposure written by a compute shader went
        // to 0, bbport #178).
        if (is_gpu_modified) {
            const u64 hash = HashGuestMemory(image.info.guest_address + mip_offset, mip_size);
            if (!is_gpu_dirty && hash != 0 && image.mip_hashes[m] == hash) {
                continue;
            }
            image.mip_hashes[m] = hash;
        }

        const u32 extent_width = mip_pitch ? std::min(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    WatchImage(image, image_copies.empty() ? "refresh: nothing to copy" : "refresh: uploading");
    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    m_substitutes.Identify(image);
    PsNativeProbe::Note(PsNativeProbe::Upload);
    scheduler.EndRendering();

    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(image.info.guest_address, image.info.guest_size);
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, image.info);
    if (!buffer) {
        // psport: left Dirty with its hashes cleared so that its next use uploads it again.
        for (const auto& copy : image_copies) {
            image.mip_hashes[copy.imageSubresource.mipLevel] = 0;
        }
        image.hash = 0;
        return;
    }
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    runtime.UploadImage(&image, buffer, image_copies);
    PsSmallTextures::NoteUpload(instance, scheduler, runtime, image);
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sampler,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth, float extra_lod_bias) {
    // Compare and plain uses of one S# need separate samplers; so do extra LOD biases.
    const u64 hash = HashCombine(HashCombine(XXH3_64bits(&sampler, sizeof(sampler)), is_depth),
                                 u64(std::bit_cast<u32>(extra_lod_bias)));

    std::scoped_lock lock{samplers_mutex};
    const auto [it, new_sampler] = samplers.try_emplace(hash, instance, sampler, border_color_base,
                                                        is_depth, extra_lod_bias);
    if (!it->second.Handle()) {
        // Sampler logged it; dropped so that a later use tries again.
        samplers.erase(it);
        return *m_default_sampler;
    }
    if (new_sampler) {
        PsNativeProbe::Note(PsNativeProbe::Other);
        samplers.at(hash).lru_id = sampler_lru_cache.Insert(hash, gc_tick);
    } else {
        sampler_lru_cache.Touch(it->second.lru_id, gc_tick);
    }

    return it->second.Handle();
}

void TextureCache::RegisterImage(ImageId image_id) {
    PsStats::g_images_registered.fetch_add(1, std::memory_order_relaxed);
    Image& image = slot_images[image_id];
    if (True(image.flags & ImageFlagBits::Registered)) [[unlikely]] {
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Image at {:#x} registered twice, the second time ignored",
                          image.info.guest_address);
        return;
    }
    image.flags |= ImageFlagBits::Registered;
    ++registry_generation;
    total_used_memory += Common::AlignUp(image.info.guest_size, 1024);
    PsStats::g_cb_live_image.fetch_add(Common::AlignUp(image.info.guest_size, 1024),
                                        std::memory_order_relaxed);
    PsStats::g_c_live_images.fetch_add(1, std::memory_order_relaxed);
    image.lru_id = lru_cache.Insert(image_id, gc_tick);
    image.lru_touched_tick = gc_tick;
    ForEachPage(image.info.guest_address, image.info.guest_size,
                [this, image_id](u64 page) { page_table[page].push_back(image_id); });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    PsStats::g_images_unregistered.fetch_add(1, std::memory_order_relaxed);
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::Registered)) [[unlikely]] {
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Image at {:#x} unregistered twice, the second time ignored",
                          image.info.guest_address);
        return;
    }
    image.flags &= ~ImageFlagBits::Registered;
    ++registry_generation;
    lru_cache.Free(image.lru_id);
    total_used_memory -= Common::AlignUp(image.info.guest_size, 1024);
    PsStats::g_cb_live_image.fetch_sub(Common::AlignUp(image.info.guest_size, 1024),
                                        std::memory_order_relaxed);
    PsStats::g_c_live_images.fetch_sub(1, std::memory_order_relaxed);
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        if (page_it == nullptr) [[unlikely]] {
            LOG_ERROR_COUNTED(Render_Vulkan,
                              "Unregistered image's page {:#x} has no entry, skipped",
                              page << PageShift);
            return;
        }
        auto& image_ids = *page_it;
        const auto vector_it = std::ranges::find(image_ids, image_id);
        if (vector_it == image_ids.end()) [[unlikely]] {
            LOG_ERROR_COUNTED(Render_Vulkan,
                              "Unregistered image is missing from page {:#x}, skipped",
                              page << PageShift);
            return;
        }
        image_ids.erase(vector_it);
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    if (!image.IsTracked()) {
        // Re-track the whole image
        image.track_addr = image_begin;
        image.track_addr_end = image_end;
        tracker.UpdatePageWatchers<1>(image_begin, image.info.guest_size);
    } else {
        if (image_begin < image.track_addr) {
            TrackImageHead(image_id);
        }
        if (image.track_addr_end < image_end) {
            TrackImageTail(image_id);
        }
    }
    MarkDirtyIfEdgesWritten(image);
    image.head_hash = 0;
    image.tail_hash = 0;
}

void TextureCache::TrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    if (image_begin == image.track_addr) {
        return;
    }
    if (image.track_addr == 0 || image_begin > image.track_addr) [[unlikely]] {
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Image at {:#x} has no tracked head before {:#x}, head left untracked",
                          image_begin, image.track_addr);
        return;
    }
    const auto size = image.track_addr - image_begin;
    image.track_addr = image_begin;
    tracker.UpdatePageWatchers<1>(image_begin, size);
}

void TextureCache::TrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_end == image.track_addr_end) {
        return;
    }
    if (image.track_addr_end == 0 || image.track_addr_end > image_end) [[unlikely]] {
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Image ending at {:#x} has no tracked tail after {:#x}, tail left "
                          "untracked",
                          image_end, image.track_addr_end);
        return;
    }
    const auto addr = image.track_addr_end;
    const auto size = image_end - image.track_addr_end;
    image.track_addr_end = image_end;
    tracker.UpdatePageWatchers<1>(addr, size);
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!image.IsTracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    image.track_addr = 0;
    image.track_addr_end = 0;
    if (size != 0) {
        tracker.UpdatePageWatchers<false>(addr, size);
    }
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (!image.IsTracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = tracker.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    // Read directly: only InvalidateMemory comes here, for a fault on this very page.
    image.head_hash = XXH3_64bits(std::bit_cast<const u8*>(image_begin), size);
    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers<false>(image_begin, size);
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (!image.IsTracked() || image.track_addr_end < image_end) {
        return;
    }
    const auto addr = tracker.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.tail_hash = XXH3_64bits(std::bit_cast<const u8*>(addr), size);
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers<false>(addr, size);
}

// psport: an untracked head or tail page reports no writes, so a guest that reused that memory
// went unseen and the image's stale GPU data was used or written back over it (shadPS4
// eedf851ade). Only the image's own bytes on those pages are compared.
void TextureCache::MarkDirtyIfEdgesWritten(Image& image) {
    const VAddr va_begin = image.info.guest_address;
    const VAddr va_end = va_begin + image.info.guest_size;
    if (image.head_hash != 0) {
        const VAddr va_head_end = std::min(tracker.GetNextPageAddr(va_begin), va_end);
        if (HashGuestMemory(va_begin, va_head_end - va_begin) != image.head_hash) {
            image.flags |= ImageFlagBits::CpuDirty;
        }
    }
    if (image.tail_hash != 0) {
        const VAddr va_tail = std::max(tracker.GetPageAddr(va_end), va_begin);
        if (HashGuestMemory(va_tail, va_end - va_tail) != image.tail_hash) {
            image.flags |= ImageFlagBits::CpuDirty;
        }
    }
}

void TextureCache::GarbageCollectImages() {
    const u64 second = u64(std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count());
    // psport: the driver's usage once a frame (or a second, without frames), not at each of the
    // hundreds of submissions a second; in between, registrations keep the count (#479).
    const u32 frame = PsStats::g_frame_number.load(std::memory_order_relaxed);
    if (instance.CanReportMemoryUsage() && (frame != m_gc_query_frame || second != gc_second)) {
        m_gc_query_frame = frame;
        total_used_memory = instance.GetDeviceMemoryUsage();
    }
    PsStats::g_cb_gc_used.store(total_used_memory, std::memory_order_relaxed);
    PsStats::g_cb_gc_trigger.store(trigger_gc_memory, std::memory_order_relaxed);
    PsStats::g_cb_gc_critical.store(critical_gc_memory, std::memory_order_relaxed);
    // psport: gc_tick (one per guest submission, hundreds a second) at each of the last 64
    // seconds, for ages in seconds. The usage compared is all of our VRAM, not only images: on a
    // discrete GPU it stays over the trigger, where an age of 16 ticks (~3 frames) evicted every
    // texture briefly off screen and uploaded it again. Below the pressure mark an image goes
    // once unused for PS_GC_IDLE_SECONDS (20): the textures of an area left behind.
    if (second != gc_second) {
        gc_second = second;
        // psport: the marks follow the driver's budget for our process, once a second on every
        // GPU: a startup budget went stale once other processes took VRAM, and on integrated GPUs
        // (Steam Deck) the usage covers system-memory heaps the startup budget left ~1 GB of, so
        // the collector evicted images used two or three frames ago on every submission.
        if (instance.CanReportMemoryUsage()) {
            SetMemoryMarks(instance.GetDeviceMemoryBudgetNow(), "live");
            // Near the budget the collector evicts by submissions (as before 0.5) rather than
            // keeping textures for seconds (NoteVramShort).
            if (!instance.IsIntegrated() && m_cb_gc_budget != 0 &&
                total_used_memory >= m_cb_gc_budget / 100 * 92 &&
                vram_short_until.load(std::memory_order_relaxed) < second + 2) {
                vram_short_until.store(second + 2, std::memory_order_relaxed);
            }
        }
        PsStats::g_coarse_second.store(u32(second), std::memory_order_relaxed);
        gc_tick_at_second[second % gc_tick_at_second.size()] = gc_tick;
    }
    if (PsToggle::Disabled(PsToggle::TextureCollector)) {
        return;
    }
    if (total_used_memory < trigger_gc_memory) {
        m_is_gc_backed_off = false;
        m_c_gc_backoff_ticks = 0;
        return;
    }
    if (IsCollectorBackedOff(second)) {
        return;
    }
    static const u64 idle_seconds = [] {
        const char* env = std::getenv("PS_GC_IDLE_SECONDS");
        return std::clamp<u64>(env ? std::strtoull(env, nullptr, 10) : 20, 1, 63);
    }();
    // Under pressure an image goes once unused for PS_GC_PRESSURE_IDLE_SECONDS (5), over the
    // critical mark for 1 s first, and only then by submissions as before (80/160 ticks, a
    // fraction of a second). On cards up to 8 GB the pressure mark was 40 % of the budget: the
    // usage stayed over it, so textures off screen for a moment were evicted and uploaded again
    // when the camera turned back (9000 a minute with a 4.5 GB budget), read over the bus each
    // time: NVIDIA testers saw the frame rate fall the longer they played.
    static const u64 pressure_idle_seconds = [] {
        const char* env = std::getenv("PS_GC_PRESSURE_IDLE_SECONDS");
        return std::clamp<u64>(env ? std::strtoull(env, nullptr, 10) : 5, 0, 63);
    }();
    // The tick at the start of that second (an older one where no submission came then).
    const auto tick_seconds_ago = [&](u64 seconds) {
        return gc_tick_at_second[(second - seconds) % gc_tick_at_second.size()];
    };
    const u64 idle_tick = tick_seconds_ago(idle_seconds);
    std::scoped_lock lock{mutex};
    bool pressured = false;
    bool aggresive = false;
    u64 below_tick = 0;
    size_t num_deletions = 0;
    u32 visited = 0;
    u32 c_freed = 0;
    u32 c_kept = 0;
    PsStats::g_c_gc_passes.fetch_add(1, std::memory_order_relaxed);
    ++m_c_gc_passes_unlogged;

    // psport: a mark counts only where evicting at most half of the textures can bring the usage
    // under it. Where the game's other memory alone sat over the pressure mark (8 GB cards), the
    // usage hardly fell with what went, and every texture unused for 5 s was evicted and uploaded
    // again all session, 1200-3000 a minute (Supermedo 4009083499); there the idle rule goes on.
    const auto is_relievable = [&](u64 cb_mark) {
        const u64 cb_images = PsStats::g_cb_live_image.load(std::memory_order_relaxed);
        return PsToggle::Disabled(PsToggle::GcRelievableMarks) ||
               total_used_memory - cb_mark < cb_images / 2;
    };
    // emergency: over the critical mark after evicting what was unused for a second.
    const auto configure = [&](bool allow_aggressive, bool emergency = false) {
        pressured = total_used_memory >= pressure_gc_memory && is_relievable(pressure_gc_memory);
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory &&
                    is_relievable(critical_gc_memory);
        const u64 ticks_to_destroy = std::min<u64>(aggresive ? 160 : pressured ? 80 : 16, gc_tick);
        below_tick = gc_tick - ticks_to_destroy;
        if (!pressured && !aggresive) {
            below_tick = std::min(below_tick, idle_tick);
        } else if (!emergency && second >= vram_short_until.load(std::memory_order_relaxed)) {
            const u64 seconds = aggresive ? 1 : pressure_idle_seconds;
            below_tick = std::min(below_tick, tick_seconds_ago(seconds));
        }
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
        visited = 0;
    };
    const auto clean_up = [&](ImageId image_id) {
        if (num_deletions == 0 || ++visited > 256) {
            return true;
        }
        auto& image = slot_images[image_id];
        // An edge the guest wrote means it reused the memory: freed without a write-back over it.
        MarkDirtyIfEdgesWritten(image);
        const bool download = image.SafeToDownload();
        const bool tiled = image.info.IsTiled();
        // psport: images that cannot go now (GPU-written: their contents exist only here, and
        // tiled ones are not written back on eviction) neither use up the deletions nor stay first
        // in line. The oldest ten being such render targets stopped the collector for good, and
        // VRAM grew with every area visited up to the pressure mark (~10 GB on 16 GB).
        if ((tiled && download) || (download && !pressured)) {
            lru_cache.Touch(image.lru_id, gc_tick);
            PsStats::g_c_gc_kept_images.fetch_add(1, std::memory_order_relaxed);
            ++c_kept;
            return false;
        }
        --num_deletions;
        if (download) {
            // psport: synchronously, while the image still protects its pages. A deferred
            // write-back landed after FreeImage had unprotected them, over whatever the game
            // had meanwhile stored there (e.g. its heap after unloading an area).
            DownloadImageMemory(image_id, true);
            ++gc_downloads;
        }
        ++gc_evictions;
        ++c_freed;
        PsStats::g_c_gc_freed_images.fetch_add(1, std::memory_order_relaxed);
        FreeImage(image_id);
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    lru_cache.ForEachItemBelow(below_tick, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        lru_cache.ForEachItemBelow(below_tick, clean_up);
    }
    if (total_used_memory >= critical_gc_memory) {
        // Still over it: what was used a moment ago goes too (out of memory otherwise).
        configure(true, true);
        lru_cache.ForEachItemBelow(below_tick, clean_up);
    }
    if (c_freed == 0) {
        BackOffCollector(second, c_kept);
    } else {
        m_c_gc_backoff_ticks = 0;
    }
    // psport: evictions under memory pressure, at most every 5 s (PS_FRAME_STATS or not).
    if (pressured || gc_downloads != 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now - gc_report_time >= std::chrono::seconds(5)) {
            std::printf("Texture cache: memory pressure, %llu of %llu MiB (critical %llu): "
                        "%llu images evicted, %llu written back since the last report\n",
                        (unsigned long long)(total_used_memory >> 20),
                        (unsigned long long)(pressure_gc_memory >> 20),
                        (unsigned long long)(critical_gc_memory >> 20),
                        (unsigned long long)gc_evictions, (unsigned long long)gc_downloads);
            gc_report_time = now;
            gc_evictions = gc_downloads = 0;
        }
    } else if (gc_evictions != 0) {
        // psport: evictions by the idle rule too, so that two runs or two cards compare.
        const auto now = std::chrono::steady_clock::now();
        if (now - gc_report_time >= std::chrono::seconds(5)) {
            std::printf("Texture cache: %llu of %llu MiB: %llu idle images evicted since the last "
                        "report (textures %llu MiB)\n",
                        (unsigned long long)(total_used_memory >> 20),
                        (unsigned long long)(pressure_gc_memory >> 20),
                        (unsigned long long)gc_evictions,
                        (unsigned long long)(PsStats::g_cb_live_image.load(
                                                 std::memory_order_relaxed) >>
                                             20));
            gc_report_time = now;
            gc_evictions = 0;
        }
    }
}

bool TextureCache::IsCollectorBackedOff(u64 second) {
    if (!m_is_gc_backed_off) {
        return false;
    }
    static constexpr u64 CB_GROWTH_TO_RESUME = 64_MB;
    const bool is_vram_short = vram_short_until.load(std::memory_order_relaxed) > second;
    const char* sz_reason = nullptr;
    if (total_used_memory >= m_cb_gc_used_at_backoff + CB_GROWTH_TO_RESUME) {
        sz_reason = "usage grew";
    } else if (is_vram_short && !m_was_vram_short_at_backoff) {
        sz_reason = "VRAM ran short";
    } else if (gc_tick < m_gc_backoff_until_tick && second < m_gc_backoff_until_second) {
        ++m_c_gc_skips_unlogged;
        PsStats::g_c_gc_skipped_passes.fetch_add(1, std::memory_order_relaxed);
        return true;
    } else {
        sz_reason = "backoff over";
    }
    m_is_gc_backed_off = false;
    const auto now = std::chrono::steady_clock::now();
    if (now - m_gc_resume_log_time >= std::chrono::seconds(5)) {
        std::printf("Texture cache: collector resumes (%s, usage %llu MiB); %llu passes skipped "
                    "since the last such line\n",
                    sz_reason, (unsigned long long)(total_used_memory >> 20),
                    (unsigned long long)m_c_gc_skips_unlogged);
        m_gc_resume_log_time = now;
        m_c_gc_skips_unlogged = 0;
    }
    return false;
}

void TextureCache::BackOffCollector(u64 second, u32 c_kept) {
    static constexpr u64 C_FIRST_BACKOFF_TICKS = 32;
    static constexpr u64 C_MAX_BACKOFF_TICKS = 1024;
    static constexpr u64 MAX_BACKOFF_SECONDS = 2;
    m_c_gc_backoff_ticks = m_c_gc_backoff_ticks == 0
                               ? C_FIRST_BACKOFF_TICKS
                               : std::min(m_c_gc_backoff_ticks * 2, C_MAX_BACKOFF_TICKS);
    m_is_gc_backed_off = true;
    m_gc_backoff_until_tick = gc_tick + m_c_gc_backoff_ticks;
    m_gc_backoff_until_second = second + MAX_BACKOFF_SECONDS;
    m_cb_gc_used_at_backoff = total_used_memory;
    m_was_vram_short_at_backoff = vram_short_until.load(std::memory_order_relaxed) > second;
    PsStats::g_c_gc_backoffs.fetch_add(1, std::memory_order_relaxed);
    ++m_c_gc_backoffs_unlogged;
    const auto now = std::chrono::steady_clock::now();
    if (now - m_gc_backoff_log_time >= std::chrono::seconds(5)) {
        std::printf("Texture cache: collector backs off for %llu submissions (at most %llu s): a "
                    "pass freed nothing (%u images kept, usage %llu MiB, starts at %llu); %llu "
                    "backoffs since the last such line\n",
                    (unsigned long long)m_c_gc_backoff_ticks,
                    (unsigned long long)MAX_BACKOFF_SECONDS, c_kept, (unsigned long long)(total_used_memory >> 20),
                    (unsigned long long)(trigger_gc_memory >> 20),
                    (unsigned long long)m_c_gc_backoffs_unlogged);
        m_gc_backoff_log_time = now;
        m_c_gc_backoffs_unlogged = 0;
    }
}

ImageId TextureCache::CreateImage(const ImageInfo& info, bool can_evict) {
    const ImageId image_id = slot_images.insert(instance, runtime, slot_image_views, info);
    Image& image = slot_images[image_id];
    if (image.IsAllocated() || !image.backing) {
        return image_id;
    }
    if (can_evict) {
        EvictForAllocation();
        if (image.backing->image.Create(image.backing->image.image_ci, false,
                                        info.props.is_sampled_only)) {
            image.NameBacking(instance.GetDevice());
            return image_id;
        }
    }
    if (!image.backing->image.Create(image.backing->image.image_ci, true, info.props.is_sampled_only)) {
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Image {}x{} at {:#x} has no memory: its views are null and the "
                          "operations on it are skipped",
                          info.size.width, info.size.height, info.guest_address);
        return image_id;
    }
    image.NameBacking(instance.GetDevice());
    return image_id;
}

void TextureCache::EvictForAllocation() {
    // Images unused in this submission whose contents need no write-back, oldest first; their
    // memory goes back once the GPU is past them (DeleteImage).
    u32 c_evicted = 0;
    lru_cache.ForEachItemBelow(gc_tick, [&](ImageId image_id) {
        if (slot_images[image_id].SafeToDownload()) {
            return false;
        }
        FreeImage(image_id);
        ++gc_evictions;
        return ++c_evicted >= 64;
    });
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    std::scoped_lock lock{samplers_mutex};
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](u64 hash) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        const size_t lru_id = samplers.at(hash).lru_id;
        samplers.erase(hash);
        sampler_lru_cache.Free(lru_id);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::NoteVramShort() {
    const u64 now = u64(std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    vram_short_until.store(now + 30, std::memory_order_relaxed);
}

void TextureCache::RunGarbageCollector() {
    SCOPE_EXIT {
        ++gc_tick;
    };

    GarbageCollectImages();
    GarbageCollectSamplers();
}

void TextureCache::TouchImage(const Image& image) {
    if (image.lru_touched_tick == gc_tick) {
        return;
    }
    image.lru_touched_tick = gc_tick;
    lru_cache.Touch(image.lru_id, gc_tick);
}

void TextureCache::DeleteImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    // Otherwise the page watchers and the page table would keep a freed image's slot.
    if (image.IsTracked()) [[unlikely]] {
        LOG_ERROR_COUNTED(Render_Vulkan, "Image at {:#x} deleted while tracked, untracked first",
                          image.info.guest_address);
        UntrackImage(image_id);
    }
    if (True(image.flags & ImageFlagBits::Registered)) [[unlikely]] {
        LOG_ERROR_COUNTED(Render_Vulkan,
                          "Image at {:#x} deleted while registered, unregistered first",
                          image.info.guest_address);
        UnregisterImage(image_id);
    }

    // Remove any registered meta areas.
    const auto& meta_info = image.info.meta_info;
    if (meta_info.cmask_addr) {
        UnregisterMeta(meta_info.cmask_addr, image.image_uid);
    }
    if (meta_info.fmask_addr) {
        UnregisterMeta(meta_info.fmask_addr, image.image_uid);
    }
    if (meta_info.htile_addr) {
        UnregisterMeta(meta_info.htile_addr, image.image_uid);
    }

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
        // A readback landing after the image is gone would write over whatever the game stores
        // there next.
        std::erase_if(m_tiled_readbacks, [&](const TiledReadback& readback) {
            if (readback.va_image != image.info.guest_address) {
                return false;
            }
            runtime.GetStagingPool().FreeDeferred(readback.download);
            return true;
        });
    }

    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.erase(image_view_id);
            }
        }
        slot_images.erase(image_id);
    });
}

} // namespace VideoCore
