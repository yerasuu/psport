// SPDX-License-Identifier: GPL-2.0-or-later
// libSceAudiodec's exports: decoder handles 1 to C_DECODER_SLOTS over the codecs in Decoders.cpp.
#include <array>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include "Abi.hpp"
#include "Decoders.hpp"
#include "common/types.h"
#include "core/libraries/libs.h"

extern "C" std::uint32_t runtime_process_sdk_version(void);

namespace Libraries::Audiodec {

namespace {

using namespace ::Audiodec;
using namespace ::Audiodec::Abi;

constexpr std::size_t C_DECODER_SLOTS = 64;
// Titles built with an older SDK may pass an MP3 or M4AAC info block of any size to create.
constexpr std::uint32_t SDK_CHECKS_BSI_SIZE = 0x01700000;
constexpr std::uint32_t M4AAC_MAX_FREQUENCY_INDEX = 11;
// Later SDKs append two words of unknown name to SceAudiodecParamM4aac, at +0x18 and +0x1C.
constexpr std::size_t I_M4AAC_WORD_18 = 6;
constexpr std::size_t I_M4AAC_WORD_1C = 7;

struct DecoderSlot {
    std::mutex lock;
    std::uint32_t codec = 0;
    std::unique_ptr<UnitDecoder> p_decoder;
    Atrac9Layout atrac9_layout{};
};

// Create and delete take the table exclusively; decodes on different handles run side by side.
std::shared_mutex s_table_lock;
std::array<DecoderSlot, C_DECODER_SLOTS> s_slots;

bool IsCodec(std::uint32_t codec) { return codec == ORBIS_AUDIODEC_TYPE_AT9 || codec == ORBIS_AUDIODEC_TYPE_MP3 || codec == ORBIS_AUDIODEC_TYPE_M4AAC; }

const char* GetCodecName(std::uint32_t codec) {
    switch (codec) {
        case ORBIS_AUDIODEC_TYPE_AT9: return "ATRAC9";
        case ORBIS_AUDIODEC_TYPE_MP3: return "MP3";
        case ORBIS_AUDIODEC_TYPE_M4AAC: return "M4AAC";
        default: return "?";
    }
}

std::int32_t RejectCodec(std::uint32_t codec) {
    static std::atomic<std::uint32_t> s_c_rejected{0};
    LogCounted(s_c_rejected, "codec type %u is not one of ATRAC9 (1), MP3 (2) or M4AAC (3)", codec);
    return ORBIS_AUDIODEC_ERROR_INVALID_TYPE;
}

std::int32_t CheckWordSize(std::int32_t word_size) {
    if (word_size == ORBIS_AUDIODEC_WORD_16BIT || word_size == ORBIS_AUDIODEC_WORD_FLOAT) return 0;
    static std::atomic<std::uint32_t> s_c_24bit{0}, s_c_invalid{0};
    if (word_size == ORBIS_AUDIODEC_WORD_24BIT) {
        LogCounted(s_c_24bit, "24-bit PCM output is not implemented");
    } else {
        LogCounted(s_c_invalid, "PCM word size %d is not valid", word_size);
    }
    return ORBIS_AUDIODEC_ERROR_INVALID_WORD_LENGTH;
}

PcmFormat ReadPcmFormat(const void* p_param) {
    return static_cast<const SceAudiodecParamHeader*>(p_param)->iBwPcm == ORBIS_AUDIODEC_WORD_16BIT ? PcmFormat::S16 : PcmFormat::Float;
}

std::int32_t RejectWordSize(std::uint32_t codec, std::int32_t word_size) {
    static std::atomic<std::uint32_t> s_c_rejected{0};
    LogCounted(s_c_rejected, "%s decoder with PCM word size %d is not valid", GetCodecName(codec), word_size);
    return ORBIS_AUDIODEC_ERROR_INVALID_WORD_LENGTH;
}

std::uint32_t ReadBsiSize(const SceAudiodecCtrl& ctrl) { return *static_cast<const std::uint32_t*>(ctrl.pBsiInfo); }

bool IsBsiSizeChecked() { return runtime_process_sdk_version() >= SDK_CHECKS_BSI_SIZE; }

std::int32_t CheckCtrlPointers(const SceAudiodecCtrl* p_ctrl) {
    std::int32_t error = 0;
    if (!p_ctrl) {
        error = ORBIS_AUDIODEC_ERROR_INVALID_CTRL_POINTER;
    } else if (!p_ctrl->pParam) {
        error = ORBIS_AUDIODEC_ERROR_INVALID_PARAM_POINTER;
    } else if (!p_ctrl->pBsiInfo) {
        error = ORBIS_AUDIODEC_ERROR_INVALID_BSI_INFO_POINTER;
    }
    if (error != 0) {
        static std::atomic<std::uint32_t> s_c_rejected{0};
        LogCounted(s_c_rejected, "null control block, parameters or info (%#x)", static_cast<unsigned>(error));
    }
    return error;
}

std::int32_t CheckCtrl(const SceAudiodecCtrl* p_ctrl, std::uint32_t codec) {
    if (const std::int32_t error = CheckCtrlPointers(p_ctrl); error != 0) return error;
    const auto& header = *static_cast<const SceAudiodecParamHeader*>(p_ctrl->pParam);
    const std::uint32_t cb_info = *static_cast<const std::uint32_t*>(p_ctrl->pBsiInfo);
    bool is_param_size_valid = false, is_info_size_valid = false;
    switch (codec) {
        case ORBIS_AUDIODEC_TYPE_AT9:
            is_param_size_valid = header.uiSize == sizeof(SceAudiodecParamAt9);
            is_info_size_valid = cb_info == sizeof(SceAudiodecAt9Info);
            break;
        case ORBIS_AUDIODEC_TYPE_MP3:
            is_param_size_valid = header.uiSize == sizeof(SceAudiodecParamMp3);
            is_info_size_valid = cb_info == sizeof(SceAudiodecMp3Info);
            break;
        case ORBIS_AUDIODEC_TYPE_M4AAC:
            is_param_size_valid = header.uiSize >= sizeof(SceAudiodecParamM4aac);
            is_info_size_valid = cb_info == sizeof(SceAudiodecM4aacInfo);
            break;
        default: break;
    }
    if (!is_param_size_valid) return ORBIS_AUDIODEC_ERROR_INVALID_PARAM_SIZE;
    if (!is_info_size_valid) return ORBIS_AUDIODEC_ERROR_INVALID_BSI_INFO_SIZE;
    return CheckWordSize(header.iBwPcm);
}

std::int32_t CheckBuffers(const SceAudiodecCtrl* p_ctrl) {
    const SceAudiodecAuInfo* p_au = p_ctrl->pAuInfo;
    const SceAudiodecPcmItem* p_pcm = p_ctrl->pPcmItem;
    if (!p_au) return ORBIS_AUDIODEC_ERROR_INVALID_AU_INFO_POINTER;
    if (!p_pcm) return ORBIS_AUDIODEC_ERROR_INVALID_PCM_ITEM_POINTER;
    if (p_au->uiSize != sizeof(SceAudiodecAuInfo)) return ORBIS_AUDIODEC_ERROR_INVALID_AU_INFO_SIZE;
    if (p_pcm->uiSize != sizeof(SceAudiodecPcmItem)) return ORBIS_AUDIODEC_ERROR_INVALID_PCM_ITEM_SIZE;
    if (!p_au->pAuAddr) return ORBIS_AUDIODEC_ERROR_INVALID_AU_POINTER;
    if (!p_pcm->pPcmAddr) return ORBIS_AUDIODEC_ERROR_INVALID_PCM_POINTER;
    if (p_au->uiAuSize == 0) return ORBIS_AUDIODEC_ERROR_INVALID_AU_SIZE;
    if (p_pcm->uiPcmSize == 0) return ORBIS_AUDIODEC_ERROR_INVALID_PCM_SIZE;
    return 0;
}

void WriteAt9Info(SceAudiodecAt9Info& info, const Atrac9Layout& layout) {
    const std::uint64_t c_superframe_samples = std::uint64_t{layout.c_frame_samples} * layout.c_frames_per_superframe;
    info.uiChannels = layout.c_channels;
    info.uiBitRate = static_cast<std::uint32_t>(std::uint64_t{layout.cb_superframe} * 8 * layout.sample_rate_hz / c_superframe_samples);
    info.uiSamplingRate = layout.sample_rate_hz;
    info.uiSuperFrameSize = layout.cb_superframe;
    info.uiFramesInSuperFrame = layout.c_frames_per_superframe;
    info.uiNextFrameSize = layout.cb_superframe;
    info.uiFrameSamples = layout.c_frame_samples;
    info.iResult = 0;
}

void WriteMp3Info(SceAudiodecMp3Info& info, std::uint32_t word) {
    info.uiHeader = word;
    info.ucCrc = (word >> 16 & 1) == 0;
    info.ucMode = static_cast<std::uint8_t>(word >> 6 & 3);
    info.ucModeExtension = static_cast<std::uint8_t>(word >> 4 & 3);
    info.ucCopyright = static_cast<std::uint8_t>(word >> 3 & 1);
    info.ucOriginal = static_cast<std::uint8_t>(word >> 2 & 1);
    info.ucEmphasis = static_cast<std::uint8_t>(word & 3);
    info.ucReserved[0] = info.ucReserved[1] = 0;
    info.iResult = 0;
}

std::int32_t CreateAt9(const SceAudiodecCtrl& ctrl, std::unique_ptr<UnitDecoder>& p_out_decoder, Atrac9Layout& out_layout) {
    static std::atomic<std::uint32_t> s_c_rejected{0};
    const auto& param = *static_cast<const SceAudiodecParamAt9*>(ctrl.pParam);
    const std::uint32_t cb_info = ReadBsiSize(ctrl);
    if (param.uiSize != sizeof(SceAudiodecParamAt9)) {
        LogCounted(s_c_rejected, "ATRAC9 parameters of %u bytes are not valid", param.uiSize);
        return ORBIS_AUDIODEC_ERROR_INVALID_PARAM_SIZE;
    }
    if (cb_info != sizeof(SceAudiodecAt9Info)) {
        LogCounted(s_c_rejected, "ATRAC9 info of %u bytes is not valid", cb_info);
        return ORBIS_AUDIODEC_ERROR_INVALID_BSI_INFO_SIZE;
    }
    // Checked before LibAtrac9 sees the config, because it indexes its six channel layouts with these bits unchecked.
    const std::uint32_t i_channel_config = param.uiConfigData[1] >> 1 & 7;
    if (i_channel_config > 5) {
        LogCounted(s_c_rejected, "ATRAC9 channel configuration %u is not valid", i_channel_config);
        return ORBIS_AUDIODEC_ERROR_AT9_INVALID_CONFIG_DATA;
    }
    p_out_decoder = OpenAtrac9(ReadPcmFormat(&param), param.uiConfigData, out_layout);
    if (!p_out_decoder) return ORBIS_AUDIODEC_ERROR_AT9_INVALID_CONFIG_DATA;
    if (param.iBwPcm != ORBIS_AUDIODEC_WORD_16BIT && param.iBwPcm != ORBIS_AUDIODEC_WORD_FLOAT) {
        p_out_decoder.reset();
        return RejectWordSize(ORBIS_AUDIODEC_TYPE_AT9, param.iBwPcm);
    }
    WriteAt9Info(*static_cast<SceAudiodecAt9Info*>(ctrl.pBsiInfo), out_layout);
    return 0;
}

std::int32_t CreateMp3(const SceAudiodecCtrl& ctrl, std::unique_ptr<UnitDecoder>& p_out_decoder) {
    static std::atomic<std::uint32_t> s_c_rejected{0};
    const auto& param = *static_cast<const SceAudiodecParamMp3*>(ctrl.pParam);
    const std::uint32_t cb_info = ReadBsiSize(ctrl);
    if (param.uiSize != sizeof(SceAudiodecParamMp3)) {
        LogCounted(s_c_rejected, "MP3 parameters of %u bytes are not valid", param.uiSize);
        return ORBIS_AUDIODEC_ERROR_INVALID_PARAM_SIZE;
    }
    if (IsBsiSizeChecked() && cb_info != sizeof(SceAudiodecMp3Info)) {
        LogCounted(s_c_rejected, "MP3 info of %u bytes is not valid", cb_info);
        return ORBIS_AUDIODEC_ERROR_INVALID_BSI_INFO_SIZE;
    }
    if (param.iBwPcm != ORBIS_AUDIODEC_WORD_16BIT) return RejectWordSize(ORBIS_AUDIODEC_TYPE_MP3, param.iBwPcm);
    p_out_decoder = OpenMp3(PcmFormat::S16);
    return p_out_decoder ? 0 : ORBIS_AUDIODEC_ERROR_API_FAIL;
}

std::int32_t CreateM4aac(const SceAudiodecCtrl& ctrl, std::unique_ptr<UnitDecoder>& p_out_decoder) {
    static std::atomic<std::uint32_t> s_c_rejected{0};
    const auto& param = *static_cast<const SceAudiodecParamM4aac*>(ctrl.pParam);
    const auto* p_words = static_cast<const std::uint32_t*>(ctrl.pParam);
    const std::uint32_t cb_info = ReadBsiSize(ctrl);
    if (IsBsiSizeChecked() && cb_info != sizeof(SceAudiodecM4aacInfo)) {
        LogCounted(s_c_rejected, "M4AAC info of %u bytes is not valid", cb_info);
        return ORBIS_AUDIODEC_ERROR_INVALID_BSI_INFO_SIZE;
    }
    const std::size_t c_words = param.uiSize / sizeof(std::uint32_t);
    if (param.uiSize % sizeof(std::uint32_t) != 0 || c_words < I_M4AAC_WORD_18 || c_words > I_M4AAC_WORD_1C + 1) {
        LogCounted(s_c_rejected, "M4AAC parameters of %u bytes are not valid", param.uiSize);
        return ORBIS_AUDIODEC_ERROR_INVALID_PARAM_SIZE;
    }
    if (c_words > I_M4AAC_WORD_18 && p_words[I_M4AAC_WORD_18] > 1) {
        LogCounted(s_c_rejected, "M4AAC parameter word +0x18 %u is not 0 or 1", p_words[I_M4AAC_WORD_18]);
        return ORBIS_AUDIODEC_ERROR_M4AAC_INVALID_WORD_18;
    }
    if (c_words > I_M4AAC_WORD_1C && p_words[I_M4AAC_WORD_1C] > 2) {
        LogCounted(s_c_rejected, "M4AAC parameter word +0x1C %u is not 0, 1 or 2", p_words[I_M4AAC_WORD_1C]);
        return ORBIS_AUDIODEC_ERROR_M4AAC_INVALID_WORD_1C;
    }
    // The firmware takes 1, 6 and 8 channels only from titles its authinfo gives AJM's full AAC codec
    // (2); psport decodes them for every title, since it has no restricted codec.
    const std::uint32_t c_channels = param.uiMaxChannels;
    if (c_channels != 1 && c_channels != 2 && c_channels != 6 && c_channels != 8) {
        LogCounted(s_c_rejected, "M4AAC with %u channels is not valid", c_channels);
        return ORBIS_AUDIODEC_ERROR_M4AAC_INVALID_MAX_CHANNELS;
    }
    if (param.iBwPcm != ORBIS_AUDIODEC_WORD_16BIT && param.iBwPcm != ORBIS_AUDIODEC_WORD_FLOAT) {
        return RejectWordSize(ORBIS_AUDIODEC_TYPE_M4AAC, param.iBwPcm);
    }
    if (param.uiEnableHeaac != 0 && (param.uiEnableHeaac != 1 || c_channels > 2)) {
        LogCounted(s_c_rejected, "M4AAC HE-AAC switch %u with %u channels is not valid", param.uiEnableHeaac, c_channels);
        return ORBIS_AUDIODEC_ERROR_M4AAC_INVALID_ENABLE_HEAAC;
    }
    const bool is_adts = param.uiConfigNumber == ORBIS_AUDIODEC_M4AAC_CONFIG_ADTS;
    if (!is_adts && param.uiConfigNumber != ORBIS_AUDIODEC_M4AAC_CONFIG_RAW) {
        LogCounted(s_c_rejected, "M4AAC config number %u is neither ADTS (1) nor raw (2)", param.uiConfigNumber);
        return ORBIS_AUDIODEC_ERROR_M4AAC_INVALID_CONFIG_NUMBER;
    }
    if (!is_adts && param.uiSamplingFreqIndex > M4AAC_MAX_FREQUENCY_INDEX) {
        LogCounted(s_c_rejected, "raw M4AAC sampling frequency index %u is not valid", param.uiSamplingFreqIndex);
        return ORBIS_AUDIODEC_ERROR_M4AAC_INVALID_SAMPLING_FREQ;
    }
    p_out_decoder = OpenAac(ReadPcmFormat(&param), is_adts, param.uiSamplingFreqIndex, c_channels);
    if (!p_out_decoder) return ORBIS_AUDIODEC_ERROR_API_FAIL;
    auto& info = *static_cast<SceAudiodecM4aacInfo*>(ctrl.pBsiInfo);
    info.uiSamplingFreq = GetAacFrequencyHz(param.uiSamplingFreqIndex);
    info.uiNumberOfChannels = c_channels;
    info.uiHeaac = 0;
    info.iResult = 0;
    return 0;
}

std::int32_t CreateUnitDecoder(const SceAudiodecCtrl& ctrl, std::uint32_t codec, std::unique_ptr<UnitDecoder>& p_out_decoder,
                               Atrac9Layout& out_layout) {
    switch (codec) {
        case ORBIS_AUDIODEC_TYPE_AT9: return CreateAt9(ctrl, p_out_decoder, out_layout);
        case ORBIS_AUDIODEC_TYPE_MP3: return CreateMp3(ctrl, p_out_decoder);
        case ORBIS_AUDIODEC_TYPE_M4AAC: return CreateM4aac(ctrl, p_out_decoder);
        default: {
            static std::atomic<std::uint32_t> s_c_unimplemented{0};
            LogCounted(s_c_unimplemented, "codec type %u is not implemented", codec);
            return ORBIS_AUDIODEC_ERROR_API_FAIL;
        }
    }
}

void LogCreate(const SceAudiodecCtrl& ctrl, std::uint32_t codec) {
    static std::atomic<std::uint32_t> s_c_logged{0};
    if (s_c_logged.fetch_add(1, std::memory_order_relaxed) >= 16) return;
    const auto& header = *static_cast<const SceAudiodecParamHeader*>(ctrl.pParam);
    if (codec == ORBIS_AUDIODEC_TYPE_M4AAC) {
        const auto& param = *static_cast<const SceAudiodecParamM4aac*>(ctrl.pParam);
        std::printf("Audiodec: create M4AAC decoder: word size %d, config %u, sampling frequency index %u, %u channels, HE-AAC %u\n",
                    param.iBwPcm, param.uiConfigNumber, param.uiSamplingFreqIndex, param.uiMaxChannels, param.uiEnableHeaac);
    } else {
        std::printf("Audiodec: create %s decoder: word size %d\n", GetCodecName(codec), header.iBwPcm);
    }
}

DecoderSlot* FindSlot(std::int32_t h_decoder) {
    if (h_decoder <= 0 || static_cast<std::size_t>(h_decoder) > C_DECODER_SLOTS) return nullptr;
    DecoderSlot& slot = s_slots[static_cast<std::size_t>(h_decoder - 1)];
    return slot.p_decoder ? &slot : nullptr;
}

std::int32_t RejectHandle(std::int32_t h_decoder) {
    static std::atomic<std::uint32_t> s_c_rejected{0};
    LogCounted(s_c_rejected, "handle %d is not an open decoder", h_decoder);
    return ORBIS_AUDIODEC_ERROR_INVALID_HANDLE;
}

s32 PS4_SYSV_ABI sceAudiodecInitLibrary(u32 codec) { return IsCodec(codec) ? 0 : RejectCodec(codec); }

s32 PS4_SYSV_ABI sceAudiodecTermLibrary(u32 codec) { return IsCodec(codec) ? 0 : RejectCodec(codec); }

// The firmware does not ask for sceAudiodecInitLibrary before a decoder is created.
s32 PS4_SYSV_ABI sceAudiodecCreateDecoder(SceAudiodecCtrl* p_ctrl, u32 codec) {
    if (const std::int32_t error = CheckCtrlPointers(p_ctrl); error != 0) return error;
    if (codec == 0 || codec > C_CODEC_TYPES) {
        static std::atomic<std::uint32_t> s_c_rejected{0};
        LogCounted(s_c_rejected, "codec type %u is not 1 to %u", codec, C_CODEC_TYPES);
        return ORBIS_AUDIODEC_ERROR_INVALID_TYPE;
    }
    std::unique_ptr<UnitDecoder> p_decoder;
    Atrac9Layout atrac9_layout{};
    if (const std::int32_t error = CreateUnitDecoder(*p_ctrl, codec, p_decoder, atrac9_layout); error != 0) return error;
    LogCreate(*p_ctrl, codec);
    std::unique_lock table(s_table_lock);
    for (std::size_t i_slot = 0; i_slot < C_DECODER_SLOTS; ++i_slot) {
        DecoderSlot& slot = s_slots[i_slot];
        if (slot.p_decoder) continue;
        slot.codec = codec;
        slot.p_decoder = std::move(p_decoder);
        slot.atrac9_layout = atrac9_layout;
        return static_cast<s32>(i_slot + 1);
    }
    static std::atomic<std::uint32_t> s_c_full{0};
    LogCounted(s_c_full, "all %zu decoder handles are in use", C_DECODER_SLOTS);
    return ORBIS_AUDIODEC_ERROR_API_FAIL;
}

s32 PS4_SYSV_ABI sceAudiodecDeleteDecoder(s32 h_decoder) {
    std::unique_lock table(s_table_lock);
    DecoderSlot* p_slot = FindSlot(h_decoder);
    if (!p_slot) return RejectHandle(h_decoder);
    p_slot->p_decoder.reset();
    return 0;
}

s32 PS4_SYSV_ABI sceAudiodecClearContext(s32 h_decoder) {
    std::shared_lock table(s_table_lock);
    DecoderSlot* p_slot = FindSlot(h_decoder);
    if (!p_slot) return RejectHandle(h_decoder);
    std::lock_guard slot_lock(p_slot->lock);
    p_slot->p_decoder->Reset();
    return 0;
}

s32 PS4_SYSV_ABI sceAudiodecDecode(s32 h_decoder, SceAudiodecCtrl* p_ctrl) {
    std::shared_lock table(s_table_lock);
    DecoderSlot* p_slot = FindSlot(h_decoder);
    if (!p_slot) return RejectHandle(h_decoder);
    if (const std::int32_t error = CheckCtrl(p_ctrl, p_slot->codec); error != 0) return error;
    if (const std::int32_t error = CheckBuffers(p_ctrl); error != 0) return error;

    std::lock_guard slot_lock(p_slot->lock);
    SceAudiodecAuInfo& au = *p_ctrl->pAuInfo;
    SceAudiodecPcmItem& pcm = *p_ctrl->pPcmItem;
    const DecodedFrame frame = p_slot->p_decoder->Decode(static_cast<const std::uint8_t*>(au.pAuAddr), au.uiAuSize,
                                                              static_cast<std::uint8_t*>(pcm.pPcmAddr), pcm.uiPcmSize);
    if (p_slot->codec == ORBIS_AUDIODEC_TYPE_M4AAC) {
        auto& info = *static_cast<SceAudiodecM4aacInfo*>(p_ctrl->pBsiInfo);
        info.iResult = frame.status == UnitStatus::Undecodable    ? ORBIS_AUDIODEC_M4AAC_RESULT_DECODE_ERROR
                       : frame.status == UnitStatus::NeedsMoreInput ? ORBIS_AUDIODEC_M4AAC_RESULT_INSUFFICIENT_DATA
                                                                    : 0;
        if (frame.c_channels) {
            info.uiSamplingFreq = frame.sample_rate_hz;
            info.uiNumberOfChannels = frame.c_channels;
            info.uiHeaac = frame.has_sbr;
        }
    }
    switch (frame.status) {
        case UnitStatus::Decoded: break;
        case UnitStatus::PcmTooSmall: {
            static std::atomic<std::uint32_t> s_c_small{0};
            LogCounted(s_c_small, "%s PCM buffer of %u bytes is too small", GetCodecName(p_slot->codec), pcm.uiPcmSize);
            return ORBIS_AUDIODEC_ERROR_INVALID_PCM_SIZE;
        }
        case UnitStatus::NeedsMoreInput:
        case UnitStatus::Undecodable: {
            static std::atomic<std::uint32_t> s_c_failed{0};
            LogCounted(s_c_failed, "%s access unit of %u bytes %s", GetCodecName(p_slot->codec), au.uiAuSize,
                       frame.status == UnitStatus::NeedsMoreInput ? "is incomplete" : "is not decodable");
            au.uiAuSize = 0;
            pcm.uiPcmSize = 0;
            return ORBIS_AUDIODEC_ERROR_API_FAIL;
        }
    }
    if (p_slot->codec == ORBIS_AUDIODEC_TYPE_MP3) WriteMp3Info(*static_cast<SceAudiodecMp3Info*>(p_ctrl->pBsiInfo), frame.mp3.word);
    if (p_slot->codec == ORBIS_AUDIODEC_TYPE_AT9) WriteAt9Info(*static_cast<SceAudiodecAt9Info*>(p_ctrl->pBsiInfo), p_slot->atrac9_layout);
    au.uiAuSize = static_cast<std::uint32_t>(frame.cb_consumed);
    pcm.uiPcmSize = static_cast<std::uint32_t>(frame.cb_produced);
    return 0;
}

}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("6Vf9WTLDoss", "libSceAudiodec", 1, "libSceAudiodec", sceAudiodecClearContext);
    LIB_FUNCTION("O3f1sLMWRvs", "libSceAudiodec", 1, "libSceAudiodec", sceAudiodecCreateDecoder);
    LIB_FUNCTION("KHXHMDLkILw", "libSceAudiodec", 1, "libSceAudiodec", sceAudiodecDecode);
    LIB_FUNCTION("Tp+ZEy69mLk", "libSceAudiodec", 1, "libSceAudiodec", sceAudiodecDeleteDecoder);
    LIB_FUNCTION("VjhsmxpcezI", "libSceAudiodec", 1, "libSceAudiodec", sceAudiodecInitLibrary);
    LIB_FUNCTION("h5jSB2QIDV0", "libSceAudiodec", 1, "libSceAudiodec", sceAudiodecTermLibrary);
}

}
