// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../droidloom-v4l2-c2/V4l2Decoder.h"

namespace droidloom::vaapic2 {
inline constexpr char kComponentName[] = "c2.droidloom.vaapi.avc.decoder";
using namespace droidloom::v4l2c2;

class VaapiDecoder final : public V4l2Component {
public:
    VaapiDecoder(const std::shared_ptr<V4l2DecoderIntf>& intf, c2_node_id_t id);
    ~VaapiDecoder() override;
    static uint32_t profiles();
    c2_status_t drain_nb(drain_mode_t /*mode*/) override {
        // Codec2 has no NO_DRAIN mode. Standalone drain is unsupported;
        // end-of-stream input work is handled by process().
        return C2_BAD_VALUE;
    }
protected:
    c2_status_t onInit() override;
    c2_status_t onStop() override;
    void onReset() override;
    void onRelease() override;
    c2_status_t onFlush() override;
    void process(const std::unique_ptr<C2Work>& work, const std::shared_ptr<C2BlockPool>& pool) override;
    c2_status_t drain(drain_mode_t mode, const std::shared_ptr<C2BlockPool>& pool) override;
private:
    bool transact(uint32_t operation, const uint8_t* data, size_t size, uint64_t id,
                  const std::shared_ptr<C2BlockPool>& pool,
                  const std::unique_ptr<C2Work>* current = nullptr);
    bool outputFrame(uint64_t id, uint32_t width, uint32_t height, const std::vector<uint8_t>& yuv,
                     const std::shared_ptr<C2BlockPool>& pool, const std::unique_ptr<C2Work>* current);
    void finishOutstanding(c2_status_t result);
    std::shared_ptr<V4l2DecoderIntf> mInterface;
    int mSocket = -1;
    bool mFailed = false;
    bool mPrependCsd = true;
    bool mLastWasCsd = false;
    std::vector<uint8_t> mCsd;
    std::set<uint64_t> mOutstanding;
    uint32_t mWidth = 0, mHeight = 0;
};
}
