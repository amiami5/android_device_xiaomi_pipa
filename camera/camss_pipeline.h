#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string>
#include <vector>

namespace pipa {

enum class BayerOrder {
    GRBG, // ov13b10 (MEDIA_BUS_FMT_SGRBG10_1X10 / pgAA)
    GBRG, // hi846   (MEDIA_BUS_FMT_SGBRG10_1X10 / pGAA)
};

struct SensorSpec {
    const char *entity_name;
    const char *csiphy_name;
    const char *csid_name;
    const char *rdi_name;
    const char *video_name;
    uint32_t mbus_code;
    uint32_t pixfmt_packed;
    BayerOrder bayer;
    int facing;      // CAMERA_FACING_BACK / CAMERA_FACING_FRONT
    int orientation; // 90 / 270
};

class CamssPipeline {
public:
    CamssPipeline();
    ~CamssPipeline();

    bool start(const SensorSpec &spec, uint32_t width, uint32_t height);
    void stop();
    bool isRunning() const { return running_; }

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    uint32_t stride() const { return bytesperline_; }

    // Captures a single packed RAW10 frame into caller-supplied buffer.
    // Returns monotonic timestamp in ns, or 0 on error.
    uint64_t captureRawFrame(std::vector<uint8_t> &out);
    void requestAbort() { abort_ = true; }
    void clearAbort() { abort_ = false; }

    // Converts packed RAW10 frame (width_ x height_, bpl=bytesperline_)
    // to NV21 / YCbCr_420_888 or RGBA_8888 with simple AE + AWB + gamma.
    void updateAutoExposureAndWb(const uint8_t *raw);
    void convertRawToYCbCr(const uint8_t *raw,
                           uint8_t *y_plane, uint32_t y_stride,
                           uint8_t *cb_plane, uint8_t *cr_plane,
                           uint32_t chroma_stride, uint32_t chroma_step,
                           uint32_t dst_w, uint32_t dst_h) const;
    void convertRawToRgba(const uint8_t *raw,
                          uint8_t *rgba, uint32_t rgba_stride_bytes,
                          uint32_t dst_w, uint32_t dst_h) const;

    // Encodes RGB24 buffer to JPEG in memory. Returns JPEG byte size (0 on failure).
    static size_t encodeRgbToJpeg(const uint8_t *rgb, uint32_t w, uint32_t h,
                                  int quality, uint8_t *dst, size_t dst_cap);
    void convertRawToRgb24(const uint8_t *raw, uint8_t *rgb,
                           uint32_t dst_w, uint32_t dst_h) const;

private:
    bool findEntity(int mfd, const char *name, uint32_t &id, std::string &devnode);
    bool setLink(int mfd, uint32_t src, uint16_t sp, uint32_t dst, uint16_t dp, bool en);
    bool setSubdevFmt(const std::string &path, uint32_t pad,
                      uint32_t w, uint32_t h, uint32_t code);
    void initSensorControls();
    void setSensorAnalogueGain(int32_t val);
    void initGammaLut();

    int mfd_ = -1;
    int vfd_ = -1;
    int sensor_fd_ = -1;
    bool running_ = false;
    volatile bool abort_ = false;
    uint32_t csiphy_id_ = 0;
    uint32_t csid_id_ = 0;
    uint32_t rdi_id_ = 0;
    bool links_enabled_ = false;

    bool has_again_ = false;
    int32_t again_min_ = 0;
    int32_t again_max_ = 0;
    int32_t again_cur_ = 0;
    uint32_t ae_frame_cnt_ = 0;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t bytesperline_ = 0;
    uint32_t sizeimage_ = 0;
    uint32_t buf_type_ = 0;
    bool is_mplane_ = true;
    BayerOrder bayer_ = BayerOrder::GRBG;

    struct MmapBuf {
        void *addr = nullptr;
        size_t len = 0;
    };
    std::vector<MmapBuf> bufs_;

    // Simple smoothed AE/AWB gains and precomputed channel LUTs
    float ae_gain_ = 1.8f;
    float r_gain_ = 1.15f;
    float g_gain_ = 1.0f;
    float b_gain_ = 1.25f;
    uint8_t gamma_lut_[256];
    uint8_t r_lut_[256];
    uint8_t g_lut_[256];
    uint8_t b_lut_[256];
    void rebuildChannelLuts();
};

} // namespace pipa
