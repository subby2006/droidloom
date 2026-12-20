// SPDX-License-Identifier: GPL-3.0-or-later
// FFmpeg supplies the H.264 parser and VA-API submission. Software output is
// deliberately rejected, so a registered hardware component cannot mask fallback.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/imgutils.h>
}
#include <va/va.h>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace {
struct Decoder {
    AVBufferRef* device = nullptr;
    AVCodecContext* codec = nullptr;
    uint32_t profiles = 0;
    ~Decoder() { avcodec_free_context(&codec); av_buffer_unref(&device); }
};
AVPixelFormat selectHardware(AVCodecContext*, const AVPixelFormat* formats) {
    for (; *formats != AV_PIX_FMT_NONE; ++formats) {
        if (*formats == AV_PIX_FMT_VAAPI) return *formats;
    }
    return AV_PIX_FMT_NONE;
}
using Callback = int (*)(void*, uint64_t, uint32_t, uint32_t, const uint8_t*, size_t);
int receive(Decoder* decoder, Callback callback, void* opaque) {
    AVFrame* hardware = av_frame_alloc();
    AVFrame* software = av_frame_alloc();
    if (!hardware || !software) { av_frame_free(&hardware); av_frame_free(&software); return AVERROR(ENOMEM); }
    int result = 0;
    while ((result = avcodec_receive_frame(decoder->codec, hardware)) >= 0) {
        if (hardware->format != AV_PIX_FMT_VAAPI || hardware->width <= 0 || hardware->height <= 0 ||
            hardware->width > 4096 || hardware->height > 4096 ||
            hardware->width % 2 || hardware->height % 2 || hardware->pts < 0) {
            result = AVERROR_INVALIDDATA; break;
        }
        result = av_hwframe_transfer_data(software, hardware, 0);
        if (result < 0) break;
        const int width = hardware->width, height = hardware->height;
        const size_t pixels = static_cast<size_t>(width) * height;
        std::vector<uint8_t> yuv(pixels * 3 / 2);
        if (software->format != AV_PIX_FMT_NV12 && software->format != AV_PIX_FMT_YUV420P) {
            result = AVERROR_INVALIDDATA; break;
        }
        for (int y = 0; y < height; ++y) {
            std::memcpy(yuv.data() + static_cast<size_t>(y) * width,
                        software->data[0] + y * software->linesize[0], width);
        }
        for (int y = 0; y < height / 2; ++y) {
            for (int x = 0; x < width / 2; ++x) {
                const size_t pos = static_cast<size_t>(y) * (width / 2) + x;
                if (software->format == AV_PIX_FMT_NV12) {
                    yuv[pixels + pos] = software->data[1][y * software->linesize[1] + 2 * x];
                    yuv[pixels + pixels / 4 + pos] = software->data[1][y * software->linesize[1] + 2 * x + 1];
                } else {
                    yuv[pixels + pos] = software->data[1][y * software->linesize[1] + x];
                    yuv[pixels + pixels / 4 + pos] = software->data[2][y * software->linesize[2] + x];
                }
            }
        }
        if (callback(opaque, static_cast<uint64_t>(hardware->pts), width, height, yuv.data(), yuv.size()) != 0) {
            result = AVERROR(EPIPE); break;
        }
        av_frame_unref(hardware); av_frame_unref(software);
    }
    av_frame_free(&hardware); av_frame_free(&software);
    return result == AVERROR(EAGAIN) || result == AVERROR_EOF ? 0 : result;
}
}

extern "C" void* dlva_create(const char* node) {
    auto decoder = std::make_unique<Decoder>();
    if (av_hwdevice_ctx_create(&decoder->device, AV_HWDEVICE_TYPE_VAAPI, node, nullptr, 0) < 0) return nullptr;
    const auto* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    bool supported = false;
    for (int i = 0; codec; ++i) {
        const auto* config = avcodec_get_hw_config(codec, i);
        if (!config) break;
        supported |= config->device_type == AV_HWDEVICE_TYPE_VAAPI &&
                     (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX);
    }
    if (!supported) return nullptr;
    auto* device = reinterpret_cast<AVHWDeviceContext*>(decoder->device->data);
    auto* vaapi = static_cast<AVVAAPIDeviceContext*>(device->hwctx);
    const int count = vaMaxNumProfiles(vaapi->display);
    if (count <= 0 || count > 1024) return nullptr;
    std::vector<VAProfile> profiles(count);
    int actual = count;
    if (vaQueryConfigProfiles(vaapi->display, profiles.data(), &actual) != VA_STATUS_SUCCESS) return nullptr;
    for (int i = 0; i < actual; ++i) {
        uint32_t bit = 0;
        switch (profiles[i]) {
            case VAProfileH264ConstrainedBaseline: bit = 1; break;
            case VAProfileH264Main: bit = 2; break;
            case VAProfileH264High: bit = 4; break;
            default: continue;
        }
        VAConfigAttrib attribute = {VAConfigAttribRTFormat, 0};
        if (vaGetConfigAttributes(vaapi->display, profiles[i], VAEntrypointVLD, &attribute, 1) == VA_STATUS_SUCCESS &&
            attribute.value != VA_ATTRIB_NOT_SUPPORTED && (attribute.value & VA_RT_FORMAT_YUV420)) {
            decoder->profiles |= bit;
        }
    }
    return decoder->profiles ? decoder.release() : nullptr;
}
extern "C" void dlva_destroy(void* decoder) { delete static_cast<Decoder*>(decoder); }
extern "C" uint32_t dlva_profiles(void* decoder) { return static_cast<Decoder*>(decoder)->profiles; }
extern "C" int dlva_open(void* opaque) {
    auto* decoder = static_cast<Decoder*>(opaque);
    if (decoder->codec) return AVERROR(EINVAL);
    const auto* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    decoder->codec = avcodec_alloc_context3(codec);
    if (!decoder->codec) return AVERROR(ENOMEM);
    decoder->codec->hw_device_ctx = av_buffer_ref(decoder->device);
    if (!decoder->codec->hw_device_ctx) return AVERROR(ENOMEM);
    decoder->codec->get_format = selectHardware;
    decoder->codec->max_pixels = 4096 * 4096;
    decoder->codec->thread_count = 1;
    decoder->codec->pkt_timebase = AVRational{1, 1};
    return avcodec_open2(decoder->codec, codec, nullptr);
}
extern "C" void dlva_flush(void* opaque) { avcodec_flush_buffers(static_cast<Decoder*>(opaque)->codec); }
extern "C" int dlva_decode(void* opaque, const uint8_t* data, size_t size, uint64_t id,
                            Callback callback, void* context) {
    auto* decoder = static_cast<Decoder*>(opaque);
    if (!data) {
        const int result = avcodec_send_packet(decoder->codec, nullptr);
        if (result < 0 && result != AVERROR_EOF) return result;
        return receive(decoder, callback, context);
    }
    if (size == 0 || size > 4 * 1024 * 1024 || id > INT64_MAX) return AVERROR(EINVAL);
    AVPacket* packet = av_packet_alloc();
    if (!packet) return AVERROR(ENOMEM);
    int result = av_new_packet(packet, static_cast<int>(size));
    if (result >= 0) {
        std::memcpy(packet->data, data, size);
        packet->pts = static_cast<int64_t>(id);
        packet->dts = AV_NOPTS_VALUE;
        result = avcodec_send_packet(decoder->codec, packet);
        if (result == AVERROR(EAGAIN)) {
            result = receive(decoder, callback, context);
            if (result >= 0) result = avcodec_send_packet(decoder->codec, packet);
        }
    }
    av_packet_free(&packet);
    if (result < 0) return result;
    return receive(decoder, callback, context);
}
