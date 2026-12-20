// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "DroidloomVaapiDec"
#include "VaapiDecoder.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <system/graphics.h>
#include <log/log.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <chrono>
#include <thread>
#include <limits>

namespace droidloom::vaapic2 {
namespace {
constexpr uint32_t kMagic = 0x31564144;
constexpr uint32_t kCaps = 1, kOpen = 2, kPacket = 3, kDrain = 4, kFlush = 5, kFrame = 6, kDone = 7;
constexpr size_t kMaxPacket = 4 * 1024 * 1024;
constexpr char kSocket[] = "/dev/socket/droidloom/vaapi";
using Header = std::array<uint32_t, 6>;
// This service is x86_64-only; every protocol integer is little endian.
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);
bool transfer(int fd, void* data, size_t size, bool writing) {
    auto* bytes = static_cast<uint8_t*>(data);
    while (size) {
        const ssize_t count = writing ? ::send(fd, bytes, size, MSG_NOSIGNAL) : ::recv(fd, bytes, size, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        bytes += count; size -= static_cast<size_t>(count);
    }
    return true;
}
int connectHost() {
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    timeval timeout{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, kSocket, sizeof(kSocket));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
        ::close(fd); return -1;
    }
    return fd;
}
Header request(uint32_t operation, size_t size = 0, uint64_t id = 0) {
    return {kMagic, operation, static_cast<uint32_t>(size), 0,
            static_cast<uint32_t>(id), static_cast<uint32_t>(id >> 32)};
}
void completeEmpty(const std::unique_ptr<C2Work>& work, c2_status_t result = C2_OK) {
    auto& output = work->worklets.front()->output;
    output.flags = static_cast<C2FrameData::flags_t>(work->input.flags & C2FrameData::FLAG_END_OF_STREAM);
    output.ordinal = work->input.ordinal; output.buffers.clear();
    work->workletsProcessed = 1; work->result = result;
}
}

VaapiDecoder::VaapiDecoder(const std::shared_ptr<V4l2DecoderIntf>& intf, c2_node_id_t id)
    : V4l2Component(std::make_shared<V4l2ComponentInterface<V4l2DecoderIntf>>(kComponentName, id, intf)),
      mInterface(intf) {}
VaapiDecoder::~VaapiDecoder() { release(); }
uint32_t VaapiDecoder::profiles() {
    int fd = connectHost();
    if (fd < 0) return 0;
    Header header = request(kCaps);
    uint32_t mask = 0;
    if (!transfer(fd, header.data(), sizeof(header), true) ||
        !transfer(fd, header.data(), sizeof(header), false) ||
        header[0] != kMagic || header[1] != kCaps || header[2] != 4 || header[3] != 0 ||
        !transfer(fd, &mask, sizeof(mask), false)) mask = 0;
    ::close(fd); return mask;
}
c2_status_t VaapiDecoder::onInit() {
    mSocket = connectHost(); mFailed = false; mPrependCsd = true; mLastWasCsd = false;
    mWidth = mHeight = 0; mCsd.clear(); mOutstanding.clear();
    if (mSocket < 0 || !transact(kOpen, nullptr, 0, 0, nullptr)) {
        onRelease(); return C2_CORRUPTED;
    }
    return C2_OK;
}
c2_status_t VaapiDecoder::onStop() { return onFlush(); }
void VaapiDecoder::onReset() { onRelease(); mCsd.clear(); mFailed = false; }
void VaapiDecoder::onRelease() {
    if (mSocket >= 0) ::close(mSocket);
    mSocket = -1; mOutstanding.clear();
}
c2_status_t VaapiDecoder::onFlush() {
    if (mSocket < 0 || !transact(kFlush, nullptr, 0, 0, nullptr)) return C2_CORRUPTED;
    mOutstanding.clear(); mPrependCsd = true; mFailed = false;
    return C2_OK;
}

bool VaapiDecoder::transact(uint32_t operation, const uint8_t* data, size_t size, uint64_t id,
                           const std::shared_ptr<C2BlockPool>& pool,
                           const std::unique_ptr<C2Work>* current) {
    if (mSocket < 0 || size > kMaxPacket) return false;
    Header header = request(operation, size, id);
    if (!transfer(mSocket, header.data(), sizeof(header), true) ||
        (size && !transfer(mSocket, const_cast<uint8_t*>(data), size, true))) return false;
    // Bound output as well as input. A packet cannot make an unlimited frame stream.
    for (unsigned frames = 0; frames <= 32; ++frames) {
        if (!transfer(mSocket, header.data(), sizeof(header), false) || header[0] != kMagic || header[3] != 0) return false;
        const uint64_t outputId = uint64_t(header[4]) | (uint64_t(header[5]) << 32);
        if (header[1] == kDone) return header[2] == 0 && outputId == id;
        if (header[1] != kFrame || !pool || header[2] < 8 || header[2] > 4096u * 4096u * 3u / 2u + 8u) return false;
        uint32_t dimensions[2];
        if (!transfer(mSocket, dimensions, sizeof(dimensions), false)) return false;
        const uint32_t w = dimensions[0], h = dimensions[1];
        if (!w || !h || w > 4096 || h > 4096 || w % 2 || h % 2 ||
            header[2] != w * h * 3 / 2 + 8 || !mOutstanding.count(outputId)) return false;
        std::vector<uint8_t> yuv(header[2] - 8);
        if (!transfer(mSocket, yuv.data(), yuv.size(), false) ||
            !outputFrame(outputId, w, h, yuv, pool, current)) return false;
    }
    return false;
}

bool VaapiDecoder::outputFrame(uint64_t id, uint32_t width, uint32_t height,
                              const std::vector<uint8_t>& yuv, const std::shared_ptr<C2BlockPool>& pool,
                              const std::unique_ptr<C2Work>* current) {
    std::shared_ptr<C2GraphicBlock> block;
    C2MemoryUsage usage{C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE};
    c2_status_t allocation = C2_BLOCKING;
    for (unsigned attempt = 0; attempt < 250 && allocation == C2_BLOCKING; ++attempt) {
        allocation = pool->fetchGraphicBlock(width, height, HAL_PIXEL_FORMAT_YCBCR_420_888, usage, &block);
        if (allocation == C2_BLOCKING) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (allocation != C2_OK || !block) return false;
    C2GraphicView view = block->map().get();
    if (view.error() != C2_OK) return false;
    const auto layout = view.layout();
    if (layout.type != C2PlanarLayout::TYPE_YUV || layout.numPlanes < 3) return false;
    size_t offset = 0;
    for (unsigned plane = 0; plane < 3; ++plane) {
        const uint32_t w = plane ? width / 2 : width, h = plane ? height / 2 : height;
        auto* destination = view.data()[plane];
        if (!destination || layout.planes[plane].allocatedDepth != 8 ||
            layout.planes[plane].colInc <= 0 || layout.planes[plane].rowInc <= 0) return false;
        for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) {
            destination[y * layout.planes[plane].rowInc + x * layout.planes[plane].colInc] = yuv[offset + y * w + x];
        }
        offset += static_cast<size_t>(w) * h;
    }
    const bool changed = width != mWidth || height != mHeight;
    mWidth = width; mHeight = height;
    if (changed) mInterface->setPictureSize(width, height);
    auto buffer = createGraphicBuffer(block, C2Rect(width, height));
    if (auto aspects = mInterface->colorAspects()) buffer->setInfo(aspects);
    auto fill = [buffer, changed, width, height](const std::unique_ptr<C2Work>& work) {
        auto& output = work->worklets.front()->output;
        output.flags = static_cast<C2FrameData::flags_t>(0);
        output.ordinal = work->input.ordinal;
        output.buffers = {buffer};
        if (changed) output.configUpdate.push_back(std::make_unique<C2StreamPictureSizeInfo::output>(0u, width, height));
        work->result = C2_OK; work->workletsProcessed = 1;
    };
    mOutstanding.erase(id);
    if (current && *current && (*current)->input.ordinal.frameIndex.peeku() == id) fill(*current);
    else if (!finishPending(id, fill)) return false;
    return true;
}

void VaapiDecoder::finishOutstanding(c2_status_t result) {
    for (uint64_t id : mOutstanding) {
        finishPending(id, [result](const std::unique_ptr<C2Work>& work) { completeEmpty(work, result); });
    }
    mOutstanding.clear();
}
void VaapiDecoder::process(const std::unique_ptr<C2Work>& work, const std::shared_ptr<C2BlockPool>& pool) {
    work->result = C2_OK; work->workletsProcessed = 0;
    if (mFailed) { completeEmpty(work, C2_CORRUPTED); return; }
    std::vector<uint8_t> packet;
    for (const auto& buffer : work->input.buffers) {
        for (const auto& block : buffer->data().linearBlocks()) {
            auto view = block.map().get();
            if (view.error() != C2_OK || view.capacity() > kMaxPacket - packet.size()) {
                completeEmpty(work, C2_BAD_VALUE); return;
            }
            packet.insert(packet.end(), view.data(), view.data() + view.capacity());
        }
    }
    if (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) {
        if (!mLastWasCsd) mCsd.clear();
        mLastWasCsd = true;
        if (packet.size() > kMaxPacket - mCsd.size()) { completeEmpty(work, C2_BAD_VALUE); return; }
        mCsd.insert(mCsd.end(), packet.begin(), packet.end()); mPrependCsd = true;
        completeEmpty(work); return;
    }
    mLastWasCsd = false;
    const uint64_t id = work->input.ordinal.frameIndex.peeku();
    bool ok = true;
    if (!packet.empty()) {
        if (mPrependCsd) {
            if (mCsd.size() > kMaxPacket - packet.size()) { completeEmpty(work, C2_BAD_VALUE); return; }
            packet.insert(packet.begin(), mCsd.begin(), mCsd.end()); mPrependCsd = false;
        }
        if (mOutstanding.size() >= 32 || !mOutstanding.insert(id).second) { completeEmpty(work, C2_BAD_VALUE); return; }
        ok = transact(kPacket, packet.data(), packet.size(), id, pool, &work);
    }
    if (ok && (work->input.flags & C2FrameData::FLAG_END_OF_STREAM)) {
        ok = transact(kDrain, nullptr, 0, id, pool, &work);
        finishOutstanding(ok ? C2_OK : C2_CORRUPTED);
        if (!work->workletsProcessed) completeEmpty(work);
        work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
    } else if (packet.empty()) completeEmpty(work);
    if (!ok) {
        mFailed = true; finishOutstanding(C2_CORRUPTED); completeEmpty(work, C2_CORRUPTED);
    }
}
c2_status_t VaapiDecoder::drain(drain_mode_t mode, const std::shared_ptr<C2BlockPool>& pool) {
    (void)pool;
    // Decoders drain on an EOS input work item, preserving its output ordinal.
    // Do not claim support for a standalone drain with no EOS work to complete.
    return mode == NO_DRAIN ? C2_OK : C2_OMITTED;
}
}
