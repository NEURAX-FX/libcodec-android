// SPDX-License-Identifier: Apache-2.0
#include "dmabuf.hpp"
#include "hidl.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext_vaapi.h>
}
#include <drm_fourcc.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <va/va_drmcommon.h>
#include <xf86drm.h>

#include <array>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {

template<class T, void (*Free)(T**)> struct AvFree {
    void operator()(T* p) const { Free(&p); }
};
template<class T, void (*Free)(T**)> using AvRef = std::unique_ptr<T, AvFree<T, Free>>;

void expect(bool pass, const char* reason) {
    if (!pass) throw std::runtime_error(reason);
}

void av_ok(int status, const char* operation) {
    if (status >= 0) return;
    char message[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(status, message, sizeof(message));
    throw std::runtime_error(std::string(operation) + ": " + message);
}

void va_ok(VAStatus status, const char* operation) {
    if (status != VA_STATUS_SUCCESS) {
        throw std::runtime_error(std::string(operation) + ": " + vaErrorStr(status));
    }
}

struct Export {
    VADRMPRIMESurfaceDescriptor desc{};
    std::array<c2::Fd, 4> fds;
};

Export export_frame(VADisplay display, VASurfaceID id, uint32_t layers, bool nv12) {
    Export out;
    va_ok(vaExportSurfaceHandle(display, id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                VA_EXPORT_SURFACE_READ_ONLY | layers, &out.desc), "export PRIME surface");
    expect(out.desc.num_objects <= out.fds.size(), "invalid exported object count");
    for (size_t i = 0; i < out.desc.num_objects; ++i) out.fds[i] = c2::Fd(out.desc.objects[i].fd);
    expect(out.desc.num_objects >= 1 && out.desc.num_objects <= (nv12 ? 2u : 1u) &&
           out.desc.fourcc == (nv12 ? VA_FOURCC_NV12 : VA_FOURCC_I420), "unexpected PRIME object layout");
    for (size_t i = 0; i < out.desc.num_objects; ++i) {
        expect(out.desc.objects[i].drm_format_modifier == DRM_FORMAT_MOD_LINEAR, "nonlinear PRIME object");
        const int flags = fcntl(out.fds[i].get(), F_GETFD);
        expect(flags >= 0 && (flags & FD_CLOEXEC), "export FD invalid or lacks CLOEXEC");
    }
    return out;
}

struct stat identity(int fd) {
    struct stat info{};
    expect(fstat(fd, &info) == 0, "stat PRIME fd failed");
    return info;
}

bool same_object(int a, int b) {
    const auto sa = identity(a), sb = identity(b);
    return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

void import_gem(int drm, int fd) {
    uint32_t handle;
    expect(drmPrimeFDToHandle(drm, fd, &handle) == 0, "DRM PRIME FD-to-handle import failed");
    int again = -1;
    const auto result = drmPrimeHandleToFD(drm, handle, DRM_CLOEXEC, &again);
    const c2::Fd roundtrip(again);
    expect(drmCloseBufferHandle(drm, handle) == 0, "DRM GEM close failed");
    expect(result == 0 && same_object(fd, roundtrip.get()), "DRM import did not preserve the DMA-BUF");
}

// Reference frames are tightly packed; exports may have coded-size padding.
void compare_pixels(const Export& frame, size_t width, size_t height, std::ifstream& reference,
                    std::vector<char>& row) {
    const auto& desc = frame.desc;
    const auto& layer = desc.layers[0];
    const bool nv12 = desc.fourcc == VA_FOURCC_NV12;
    expect(desc.width >= width && desc.height >= height, "PRIME surface smaller than visible frame");
    row.resize(width);
    for (size_t plane = 0; plane < layer.num_planes; ++plane) {
        const size_t w = width >> (plane != 0 && !nv12), h = height >> (plane != 0);
        const auto index = layer.object_index[plane];
        expect(index < desc.num_objects, "invalid PRIME object index");
        const int fd = frame.fds[index].get();
        const uint64_t bytes = desc.objects[index].size, off = layer.offset[plane], pitch = layer.pitch[plane];
        expect(identity(fd).st_size == static_cast<off_t>(bytes), "wrong PRIME size");
        expect(w && h && pitch >= w && off + (h - 1) * pitch + w <= bytes, "PRIME plane exceeds DMA-BUF");
        c2::CpuView view(fd, bytes, false);
        for (size_t y = 0; y < h; ++y) {
            expect(static_cast<bool>(reference.read(row.data(), w)), "truncated software reference");
            expect(std::memcmp(row.data(), view.data() + off + y * pitch, w) == 0,
                   plane ? "exported chroma differs from reference" : "exported luma differs from reference");
        }
        view.finish();
    }
}

struct Probe {
    VASurfaceAttrib pixel{};
    VASurfaceID surface = VA_INVALID_ID;
    c2::Fd backing;
    bool replaced = false;
};

AVPixelFormat request_format(AVCodecContext* codec, const AVPixelFormat* choices) {
    for (; *choices != AV_PIX_FMT_NONE; ++choices) {
        if (*choices != AV_PIX_FMT_VAAPI) continue;
        AVBufferRef* frames = nullptr;
        if (avcodec_get_hw_frames_parameters(codec, codec->hw_device_ctx, *choices, &frames) < 0)
            return AV_PIX_FMT_NONE;
        auto* ctx = reinterpret_cast<AVHWFramesContext*>(frames->data);
        auto& probe = *static_cast<Probe*>(codec->opaque);
        auto* pixel = &probe.pixel;
        ctx->sw_format = pixel->value.value.i == VA_FOURCC_NV12 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
        // get_hw_frames_parameters also sets a VA pixel-format attribute.
        // Changing sw_format alone leaves the decoder's I420 request in place.
        auto* va = static_cast<AVVAAPIFramesContext*>(ctx->hwctx);
        va->attributes = pixel;
        va->nb_attributes = 1;
        if (av_hwframe_ctx_init(frames) < 0) {
            av_buffer_unref(&frames);
            return AV_PIX_FMT_NONE;
        }
        // Export a pool surface before decoding, then return it to the pool.
        // Hold the FD across replacement and decoder destruction.
        AvRef<AVFrame, av_frame_free> idle(av_frame_alloc());
        if (!idle || av_hwframe_get_buffer(frames, idle.get(), 0) < 0) {
            av_buffer_unref(&frames);
            return AV_PIX_FMT_NONE;
        }
        probe.surface = static_cast<VASurfaceID>(reinterpret_cast<uintptr_t>(idle->data[3]));
        const auto display = static_cast<AVVAAPIDeviceContext*>(ctx->device_ctx->hwctx)->display;
        try {
            const bool nv12 = ctx->sw_format == AV_PIX_FMT_NV12;
            auto first = export_frame(display, probe.surface, VA_EXPORT_SURFACE_SEPARATE_LAYERS, nv12);
            auto second = export_frame(display, probe.surface, VA_EXPORT_SURFACE_COMPOSED_LAYERS, nv12);
            expect(first.desc.num_layers == (nv12 ? 2u : 3u) && second.desc.num_layers == 1 &&
                   first.fds[0].get() != second.fds[0].get() && same_object(first.fds[0].get(), second.fds[0].get()),
                   "idle surface exports do not share backing");
            probe.backing = std::move(first.fds[0]);
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
            av_buffer_unref(&frames);
            return AV_PIX_FMT_NONE;
        }
        codec->hw_frames_ctx = frames;
        return *choices;
    }
    return AV_PIX_FMT_NONE;
}

} // namespace

int main(int argc, char** argv) try {
    expect(argc == 5, "usage: c2-prime-test input.mp4 render-node i420|nv12 reference.yuv");
    const bool nv12 = std::strcmp(argv[3], "nv12") == 0;
    expect(nv12 || std::strcmp(argv[3], "i420") == 0, "unknown requested format");
    Probe probe;
    auto& pixel = probe.pixel;
    pixel.type = VASurfaceAttribPixelFormat;
    pixel.flags = VA_SURFACE_ATTRIB_SETTABLE;
    pixel.value.type = VAGenericValueTypeInteger;
    pixel.value.value.i = nv12 ? VA_FOURCC_NV12 : VA_FOURCC_I420;
    std::ifstream reference(argv[4], std::ios::binary);
    expect(reference.is_open(), "cannot open software reference");
    std::vector<char> row;
    c2::Fd drm(open(argv[2], O_RDWR | O_CLOEXEC)); // separate GEM namespace from libva
    expect(drm.get() >= 0, "cannot open DRM render node");
    struct Held { Export frame; size_t width, height; };
    std::vector<Held> held;
    {
        AVFormatContext* in = nullptr;
        av_ok(avformat_open_input(&in, argv[1], nullptr, nullptr), "open fixture");
        AvRef<AVFormatContext, avformat_close_input> input(in);
        const AVCodec* decoder = nullptr;
        const auto video = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
        av_ok(video, "select AVC stream");
        AvRef<AVCodecContext, avcodec_free_context> codec(avcodec_alloc_context3(decoder));
        AvRef<AVPacket, av_packet_free> packet(av_packet_alloc());
        AvRef<AVFrame, av_frame_free> frame(av_frame_alloc());
        expect(codec && packet && frame, "allocate FFmpeg test objects");
        av_ok(avcodec_parameters_to_context(codec.get(), in->streams[video]->codecpar), "configure decoder");
        av_ok(av_hwdevice_ctx_create(&codec->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI, argv[2], nullptr, 0), "open VA display");
        const auto* hw = reinterpret_cast<const AVHWDeviceContext*>(codec->hw_device_ctx->data);
        const auto display = static_cast<const AVVAAPIDeviceContext*>(hw->hwctx)->display;
        codec->thread_count = 1;
        codec->opaque = &probe;
        codec->get_format = request_format;
        av_ok(avcodec_open2(codec.get(), decoder, nullptr), "force VA decode");
        auto receive = [&] {
            for (;;) {
                const auto ret = avcodec_receive_frame(codec.get(), frame.get());
                if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
                av_ok(ret, "receive VA frame");
                expect(frame->format == AV_PIX_FMT_VAAPI, "decoder returned a software frame");
                const auto surface = static_cast<VASurfaceID>(reinterpret_cast<uintptr_t>(frame->data[3]));
                auto composed = export_frame(display, surface, VA_EXPORT_SURFACE_COMPOSED_LAYERS, nv12);
                if (held.empty()) {
                    VADRMPRIMESurfaceDescriptor denied{};
                    expect(vaExportSurfaceHandle(display, surface, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                                 VA_EXPORT_SURFACE_READ_WRITE, &denied) == VA_STATUS_ERROR_FLAG_NOT_SUPPORTED,
                           "writable PRIME export was not refused");
                }
                if (surface == probe.surface) {
                    expect(!same_object(probe.backing.get(), composed.fds[0].get()), "decoder exported stale idle backing");
                    probe.replaced = true;
                }
                const auto separate = export_frame(display, surface, VA_EXPORT_SURFACE_SEPARATE_LAYERS, nv12);
                expect(composed.desc.num_objects == separate.desc.num_objects, "export object counts disagree");
                for (size_t i = 0; i < composed.desc.num_objects; ++i) {
                    const auto fd = composed.fds[i].get(), other = separate.fds[i].get();
                    expect(fd != other && same_object(fd, other), "repeated export did not duplicate the same object");
                    expect(composed.desc.objects[i].size == separate.desc.objects[i].size, "PRIME object sizes disagree");
                    import_gem(drm.get(), fd);
                }
                const auto& layer = composed.desc.layers[0];
                const uint32_t planes = nv12 ? 2 : 3;
                expect(composed.desc.num_layers == 1 && layer.drm_format == (nv12 ? DRM_FORMAT_NV12 : DRM_FORMAT_YUV420) &&
                       layer.num_planes == planes && separate.desc.num_layers == planes &&
                       composed.desc.width == separate.desc.width && composed.desc.height == separate.desc.height,
                       "wrong PRIME layer layouts");
                if (composed.desc.num_objects == 2) {
                    expect(layer.object_index[0] != layer.object_index[1] &&
                           !same_object(composed.fds[0].get(), composed.fds[1].get()), "split NV12 planes share an object");
                }
                for (size_t i = 0; i < planes; ++i) {
                    const auto& p = separate.desc.layers[i];
                    expect(p.drm_format == (nv12 && i == 1 ? DRM_FORMAT_GR88 : DRM_FORMAT_R8) &&
                           p.num_planes == 1 && p.object_index[0] == layer.object_index[i] &&
                           p.offset[0] == layer.offset[i] && p.pitch[0] == layer.pitch[i], "PRIME plane layouts disagree");
                }
                expect(frame->width > 0 && frame->height > 0 && !(frame->width % 2) && !(frame->height % 2),
                       "expected even visible fixture dimensions");
                compare_pixels(composed, frame->width, frame->height, reference, row);
                held.push_back({std::move(composed), size_t(frame->width), size_t(frame->height)});
                av_frame_unref(frame.get()); // let FFmpeg reuse this VASurfaceID while the FD remains owned here
            }
        };
        int status;
        while ((status = av_read_frame(in, packet.get())) >= 0) {
            if (packet->stream_index == video) {
                av_ok(avcodec_send_packet(codec.get(), packet.get()), "submit AVC packet");
                receive();
            }
            av_packet_unref(packet.get());
        }
        if (status != AVERROR_EOF) av_ok(status, "read fixture");
        av_ok(avcodec_send_packet(codec.get(), nullptr), "drain AVC decoder");
        receive();
    }
    expect(probe.replaced, "probed surface was not reused for decoding");
    import_gem(drm.get(), probe.backing.get());
    expect(held.size() == 29, "expected 29 hardware frames");
    expect(reference.peek() == std::ifstream::traits_type::eof(), "extra frames in software reference");
    reference.clear();
    reference.seekg(0);
    for (const auto& item : held) compare_pixels(item.frame, item.width, item.height, reference, row);
    std::cout << "DRM PRIME " << argv[3] << ": all 29 retained exports match software after decoder teardown.\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "c2-prime-test: " << e.what() << '\n';
    return 1;
}
