#define LOG_TAG "CameraPipa"

#include "camss_pipeline.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <jpeglib.h>
#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <log/log.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace pipa {

static inline uint8_t clamp_u8(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static inline uint8_t read_raw10_top8(const uint8_t *row, uint32_t x) {
    // MIPI CSI-2 RAW10 packed: 4 pixels per 5 bytes, top 8 bits are bytes 0..3.
    const uint32_t grp = x >> 2;
    const uint32_t idx = x & 3;
    return row[grp * 5 + idx];
}

static std::string devnodeForMajMin(uint32_t maj, uint32_t min) {
    char target[32];
    snprintf(target, sizeof(target), "%u:%u", maj, min);

    DIR *dir = opendir("/sys/class/video4linux");
    if (!dir)
        return {};

    std::string result;
    struct dirent *de;
    while ((de = readdir(dir)) != nullptr) {
        if (de->d_name[0] == '.')
            continue;
        std::string devfile = std::string("/sys/class/video4linux/") + de->d_name + "/dev";
        std::ifstream ifs(devfile);
        std::string val;
        if (ifs && std::getline(ifs, val) && val == target) {
            result = std::string("/dev/") + de->d_name;
            break;
        }
    }
    closedir(dir);
    return result;
}

CamssPipeline::CamssPipeline() {
    initGammaLut();
}

CamssPipeline::~CamssPipeline() {
    stop();
}

void CamssPipeline::initGammaLut() {
    // Mild sRGB-like gamma curve to lift shadows on linear RAW data.
    constexpr float inv_gamma = 1.0f / 2.2f;
    for (int i = 0; i < 256; i++) {
        float x = static_cast<float>(i) / 255.0f;
        float y = std::pow(x, inv_gamma);
        gamma_lut_[i] = clamp_u8(static_cast<int>(y * 255.0f + 0.5f));
    }
}

bool CamssPipeline::findEntity(int mfd, const char *name, uint32_t &id, std::string &devnode) {
    struct media_entity_desc ent;
    memset(&ent, 0, sizeof(ent));
    ent.id = MEDIA_ENT_ID_FLAG_NEXT;
    while (ioctl(mfd, MEDIA_IOC_ENUM_ENTITIES, &ent) == 0) {
        if (strcmp(ent.name, name) == 0) {
            id = ent.id;
            devnode = devnodeForMajMin(ent.v4l.major, ent.v4l.minor);
            return !devnode.empty();
        }
        ent.id |= MEDIA_ENT_ID_FLAG_NEXT;
    }
    return false;
}

bool CamssPipeline::setLink(int mfd, uint32_t src, uint16_t sp,
                            uint32_t dst, uint16_t dp, bool en) {
    struct media_link_desc link;
    memset(&link, 0, sizeof(link));
    link.source.entity = src;
    link.source.index = sp;
    link.source.flags = MEDIA_PAD_FL_SOURCE;
    link.sink.entity = dst;
    link.sink.index = dp;
    link.sink.flags = MEDIA_PAD_FL_SINK;
    link.flags = en ? MEDIA_LNK_FL_ENABLED : 0;
    if (ioctl(mfd, MEDIA_IOC_SETUP_LINK, &link) < 0) {
        ALOGE("SETUP_LINK %u:%u -> %u:%u (%d) failed: %s",
              src, sp, dst, dp, en ? 1 : 0, strerror(errno));
        return false;
    }
    return true;
}

bool CamssPipeline::setSubdevFmt(const std::string &path, uint32_t pad,
                                 uint32_t w, uint32_t h, uint32_t code) {
    int fd = open(path.c_str(), O_RDWR);
    if (fd < 0) {
        ALOGE("open %s failed: %s", path.c_str(), strerror(errno));
        return false;
    }
    struct v4l2_subdev_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.pad = pad;
    fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    fmt.format.width = w;
    fmt.format.height = h;
    fmt.format.code = code;
    fmt.format.field = V4L2_FIELD_NONE;
    int ret = ioctl(fd, VIDIOC_SUBDEV_S_FMT, &fmt);
    if (ret < 0) {
        ALOGE("S_FMT %s pad %u (%ux%u 0x%x) failed: %s",
              path.c_str(), pad, w, h, code, strerror(errno));
    }
    close(fd);
    return ret == 0;
}

bool CamssPipeline::start(const SensorSpec &spec, uint32_t w, uint32_t h) {
    stop();

    bayer_ = spec.bayer;
    ae_gain_ = 1.8f;
    r_gain_ = 1.15f;
    g_gain_ = 1.0f;
    b_gain_ = 1.25f;

    mfd_ = open("/dev/media0", O_RDWR);
    if (mfd_ < 0) {
        ALOGE("open /dev/media0 failed: %s", strerror(errno));
        return false;
    }

    uint32_t sensor_id = 0, video_id = 0;
    std::string sensor_dev, csiphy_dev, csid_dev, rdi_dev, video_dev;
    if (!findEntity(mfd_, spec.entity_name, sensor_id, sensor_dev) ||
        !findEntity(mfd_, spec.csiphy_name, csiphy_id_, csiphy_dev) ||
        !findEntity(mfd_, spec.csid_name, csid_id_, csid_dev) ||
        !findEntity(mfd_, spec.rdi_name, rdi_id_, rdi_dev) ||
        !findEntity(mfd_, spec.video_name, video_id, video_dev)) {
        ALOGE("Failed to locate entities for %s", spec.entity_name);
        stop();
        return false;
    }

    if (!setLink(mfd_, csiphy_id_, 1, csid_id_, 0, true) ||
        !setLink(mfd_, csid_id_, 1, rdi_id_, 0, true)) {
        stop();
        return false;
    }
    links_enabled_ = true;

    if (!setSubdevFmt(sensor_dev, 0, w, h, spec.mbus_code) ||
        !setSubdevFmt(csiphy_dev, 0, w, h, spec.mbus_code) ||
        !setSubdevFmt(csiphy_dev, 1, w, h, spec.mbus_code) ||
        !setSubdevFmt(csid_dev, 0, w, h, spec.mbus_code) ||
        !setSubdevFmt(csid_dev, 1, w, h, spec.mbus_code) ||
        !setSubdevFmt(rdi_dev, 0, w, h, spec.mbus_code) ||
        !setSubdevFmt(rdi_dev, 1, w, h, spec.mbus_code)) {
        stop();
        return false;
    }

    vfd_ = open(video_dev.c_str(), O_RDWR | O_NONBLOCK);
    if (vfd_ < 0) {
        ALOGE("open %s failed: %s", video_dev.c_str(), strerror(errno));
        stop();
        return false;
    }

    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (ioctl(vfd_, VIDIOC_QUERYCAP, &cap) < 0) {
        ALOGE("QUERYCAP %s failed: %s", video_dev.c_str(), strerror(errno));
        stop();
        return false;
    }
    is_mplane_ = (cap.device_caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) != 0;
    buf_type_ = is_mplane_ ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
                           : V4L2_BUF_TYPE_VIDEO_CAPTURE;

    struct v4l2_format vfmt;
    memset(&vfmt, 0, sizeof(vfmt));
    vfmt.type = buf_type_;
    if (is_mplane_) {
        vfmt.fmt.pix_mp.width = w;
        vfmt.fmt.pix_mp.height = h;
        vfmt.fmt.pix_mp.pixelformat = spec.pixfmt_packed;
        vfmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
        vfmt.fmt.pix_mp.num_planes = 1;
    } else {
        vfmt.fmt.pix.width = w;
        vfmt.fmt.pix.height = h;
        vfmt.fmt.pix.pixelformat = spec.pixfmt_packed;
        vfmt.fmt.pix.field = V4L2_FIELD_NONE;
    }
    if (ioctl(vfd_, VIDIOC_S_FMT, &vfmt) < 0) {
        ALOGE("S_FMT %s failed: %s", video_dev.c_str(), strerror(errno));
        stop();
        return false;
    }
    if (is_mplane_) {
        width_ = vfmt.fmt.pix_mp.width;
        height_ = vfmt.fmt.pix_mp.height;
        bytesperline_ = vfmt.fmt.pix_mp.plane_fmt[0].bytesperline;
        sizeimage_ = vfmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    } else {
        width_ = vfmt.fmt.pix.width;
        height_ = vfmt.fmt.pix.height;
        bytesperline_ = vfmt.fmt.pix.bytesperline;
        sizeimage_ = vfmt.fmt.pix.sizeimage;
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = buf_type_;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(vfd_, VIDIOC_REQBUFS, &req) < 0 || req.count == 0) {
        ALOGE("REQBUFS %s failed: %s", video_dev.c_str(), strerror(errno));
        stop();
        return false;
    }

    bufs_.resize(req.count);
    for (uint32_t i = 0; i < req.count; i++) {
        struct v4l2_buffer b;
        struct v4l2_plane planes[1];
        memset(&b, 0, sizeof(b));
        memset(planes, 0, sizeof(planes));
        b.type = buf_type_;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        if (is_mplane_) {
            b.m.planes = planes;
            b.length = 1;
        }
        if (ioctl(vfd_, VIDIOC_QUERYBUF, &b) < 0) {
            ALOGE("QUERYBUF %u failed: %s", i, strerror(errno));
            stop();
            return false;
        }
        uint32_t off = is_mplane_ ? planes[0].m.mem_offset : b.m.offset;
        size_t len = is_mplane_ ? planes[0].length : b.length;
        void *addr = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, vfd_, off);
        if (addr == MAP_FAILED) {
            ALOGE("mmap %u failed: %s", i, strerror(errno));
            stop();
            return false;
        }
        bufs_[i] = {addr, len};
        if (ioctl(vfd_, VIDIOC_QBUF, &b) < 0) {
            ALOGE("QBUF %u failed: %s", i, strerror(errno));
            stop();
            return false;
        }
    }

    if (ioctl(vfd_, VIDIOC_STREAMON, &buf_type_) < 0) {
        ALOGE("STREAMON %s failed: %s", video_dev.c_str(), strerror(errno));
        stop();
        return false;
    }

    running_ = true;
    ALOGI("Started %s (%ux%u bpl=%u size=%u) via %s",
          spec.entity_name, width_, height_, bytesperline_, sizeimage_, video_dev.c_str());
    return true;
}

void CamssPipeline::stop() {
    if (vfd_ >= 0) {
        if (running_) {
            ioctl(vfd_, VIDIOC_STREAMOFF, &buf_type_);
            running_ = false;
        }
        for (auto &buf : bufs_) {
            if (buf.addr && buf.addr != MAP_FAILED) {
                munmap(buf.addr, buf.len);
            }
        }
        bufs_.clear();
        close(vfd_);
        vfd_ = -1;
    }
    if (mfd_ >= 0) {
        if (links_enabled_) {
            setLink(mfd_, csid_id_, 1, rdi_id_, 0, false);
            setLink(mfd_, csiphy_id_, 1, csid_id_, 0, false);
            links_enabled_ = false;
        }
        close(mfd_);
        mfd_ = -1;
    }
}

uint64_t CamssPipeline::captureRawFrame(std::vector<uint8_t> &out) {
    if (!running_ || vfd_ < 0)
        return 0;

    struct pollfd pfd = { .fd = vfd_, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, 2000);
    if (pr <= 0) {
        ALOGW("captureRawFrame poll returned %d (%s)", pr, strerror(errno));
        return 0;
    }

    struct v4l2_buffer b;
    struct v4l2_plane planes[1];
    memset(&b, 0, sizeof(b));
    memset(planes, 0, sizeof(planes));
    b.type = buf_type_;
    b.memory = V4L2_MEMORY_MMAP;
    if (is_mplane_) {
        b.m.planes = planes;
        b.length = 1;
    }
    if (ioctl(vfd_, VIDIOC_DQBUF, &b) < 0) {
        ALOGW("DQBUF failed: %s", strerror(errno));
        return 0;
    }

    size_t used = is_mplane_ ? planes[0].bytesused : b.bytesused;
    if (used > bufs_[b.index].len)
        used = bufs_[b.index].len;
    if (out.size() < used)
        out.resize(used);
    memcpy(out.data(), bufs_[b.index].addr, used);

    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    uint64_t ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + ts.tv_nsec;

    if (ioctl(vfd_, VIDIOC_QBUF, &b) < 0) {
        ALOGW("re-QBUF failed: %s", strerror(errno));
    }
    return ns;
}

void CamssPipeline::updateAutoExposureAndWb(const uint8_t *raw) {
    if (width_ < 4 || height_ < 4)
        return;

    uint64_t sum_r = 0, sum_g = 0, sum_b = 0, cnt = 0;
    const uint32_t step_x = std::max(2u, (width_ / 64u) & ~1u);
    const uint32_t step_y = std::max(2u, (height_ / 48u) & ~1u);

    for (uint32_t y = 0; y + 1 < height_; y += step_y) {
        const uint8_t *r0 = raw + y * bytesperline_;
        const uint8_t *r1 = r0 + bytesperline_;
        for (uint32_t x = 0; x + 1 < width_; x += step_x) {
            int p00 = read_raw10_top8(r0, x);
            int p01 = read_raw10_top8(r0, x + 1);
            int p10 = read_raw10_top8(r1, x);
            int p11 = read_raw10_top8(r1, x + 1);
            int r, g, b;
            if (bayer_ == BayerOrder::GRBG) {
                g = (p00 + p11) >> 1;
                r = p01;
                b = p10;
            } else {
                g = (p00 + p11) >> 1;
                b = p01;
                r = p10;
            }
            sum_r += r;
            sum_g += g;
            sum_b += b;
            cnt++;
        }
    }
    if (!cnt)
        return;

    float avg_r = std::max(1.0f, static_cast<float>(sum_r) / cnt);
    float avg_g = std::max(1.0f, static_cast<float>(sum_g) / cnt);
    float avg_b = std::max(1.0f, static_cast<float>(sum_b) / cnt);

    // Target linear average ~52 (becomes ~118 after gamma 2.2)
    float cur_luma = 0.299f * avg_r + 0.587f * avg_g + 0.114f * avg_b;
    float target_ae = std::clamp(52.0f / std::max(4.0f, cur_luma), 0.7f, 6.0f);
    ae_gain_ = ae_gain_ * 0.8f + target_ae * 0.2f;

    float target_r = std::clamp(avg_g / avg_r, 0.7f, 2.2f);
    float target_b = std::clamp(avg_g / avg_b, 0.7f, 2.2f);
    r_gain_ = r_gain_ * 0.85f + target_r * 0.15f;
    b_gain_ = b_gain_ * 0.85f + target_b * 0.15f;
}

static inline void sample_bayer_rgb(const uint8_t *raw, uint32_t bpl,
                                    uint32_t sx, uint32_t sy, BayerOrder order,
                                    float rg, float gg, float bg,
                                    const uint8_t *gamma_lut,
                                    uint8_t &out_r, uint8_t &out_g, uint8_t &out_b) {
    // Align to 2x2 Bayer cell (superpixel demosaic: fast & clean!)
    const uint32_t bx = sx & ~1u;
    const uint32_t by = sy & ~1u;
    const uint8_t *r0 = raw + by * bpl;
    const uint8_t *r1 = r0 + bpl;
    int p00 = read_raw10_top8(r0, bx);
    int p01 = read_raw10_top8(r0, bx + 1);
    int p10 = read_raw10_top8(r1, bx);
    int p11 = read_raw10_top8(r1, bx + 1);

    int r, g, b;
    if (order == BayerOrder::GRBG) {
        g = (p00 + p11) >> 1;
        r = p01;
        b = p10;
    } else {
        g = (p00 + p11) >> 1;
        b = p01;
        r = p10;
    }
    // Subtract small black level (~16 in 8-bit RAW10 top bits) and apply gains.
    int rl = clamp_u8(static_cast<int>((r - 12) * rg));
    int gl = clamp_u8(static_cast<int>((g - 12) * gg));
    int bl = clamp_u8(static_cast<int>((b - 12) * bg));
    out_r = gamma_lut[rl];
    out_g = gamma_lut[gl];
    out_b = gamma_lut[bl];
}

void CamssPipeline::convertRawToYCbCr(const uint8_t *raw,
                                      uint8_t *y_plane, uint32_t y_stride,
                                      uint8_t *cb_plane, uint8_t *cr_plane,
                                      uint32_t chroma_stride, uint32_t chroma_step,
                                      uint32_t dst_w, uint32_t dst_h) const {
    if (width_ < 2 || height_ < 2 || dst_w == 0 || dst_h == 0)
        return;

    const float rg = ae_gain_ * r_gain_;
    const float gg = ae_gain_ * g_gain_;
    const float bg = ae_gain_ * b_gain_;
    const uint32_t max_sx = width_ - 2;
    const uint32_t max_sy = height_ - 2;

    for (uint32_t dy = 0; dy < dst_h; dy++) {
        uint32_t sy = std::min(max_sy, (dy * height_) / dst_h);
        uint8_t *y_row = y_plane + dy * y_stride;
        bool do_uv = ((dy & 1) == 0) && cb_plane && cr_plane;
        uint8_t *cb_row = do_uv ? (cb_plane + (dy >> 1) * chroma_stride) : nullptr;
        uint8_t *cr_row = do_uv ? (cr_plane + (dy >> 1) * chroma_stride) : nullptr;

        for (uint32_t dx = 0; dx < dst_w; dx++) {
            uint32_t sx = std::min(max_sx, (dx * width_) / dst_w);
            uint8_t r, g, b;
            sample_bayer_rgb(raw, bytesperline_, sx, sy, bayer_,
                             rg, gg, bg, gamma_lut_, r, g, b);
            int y = (77 * r + 150 * g + 29 * b) >> 8;
            y_row[dx] = clamp_u8(y);
            if (do_uv && (dx & 1) == 0) {
                int u = ((-43 * r - 85 * g + 128 * b) >> 8) + 128;
                int v = ((128 * r - 107 * g - 21 * b) >> 8) + 128;
                uint32_t idx = (dx >> 1) * chroma_step;
                cb_row[idx] = clamp_u8(u);
                cr_row[idx] = clamp_u8(v);
            }
        }
    }
}

void CamssPipeline::convertRawToRgba(const uint8_t *raw,
                                     uint8_t *rgba, uint32_t rgba_stride_bytes,
                                     uint32_t dst_w, uint32_t dst_h) const {
    if (width_ < 2 || height_ < 2 || dst_w == 0 || dst_h == 0)
        return;

    const float rg = ae_gain_ * r_gain_;
    const float gg = ae_gain_ * g_gain_;
    const float bg = ae_gain_ * b_gain_;
    const uint32_t max_sx = width_ - 2;
    const uint32_t max_sy = height_ - 2;

    for (uint32_t dy = 0; dy < dst_h; dy++) {
        uint32_t sy = std::min(max_sy, (dy * height_) / dst_h);
        uint8_t *row = rgba + dy * rgba_stride_bytes;
        for (uint32_t dx = 0; dx < dst_w; dx++) {
            uint32_t sx = std::min(max_sx, (dx * width_) / dst_w);
            uint8_t r, g, b;
            sample_bayer_rgb(raw, bytesperline_, sx, sy, bayer_,
                             rg, gg, bg, gamma_lut_, r, g, b);
            row[dx * 4 + 0] = r;
            row[dx * 4 + 1] = g;
            row[dx * 4 + 2] = b;
            row[dx * 4 + 3] = 255;
        }
    }
}

void CamssPipeline::convertRawToRgb24(const uint8_t *raw, uint8_t *rgb,
                                      uint32_t dst_w, uint32_t dst_h) const {
    if (width_ < 2 || height_ < 2 || dst_w == 0 || dst_h == 0)
        return;

    const float rg = ae_gain_ * r_gain_;
    const float gg = ae_gain_ * g_gain_;
    const float bg = ae_gain_ * b_gain_;
    const uint32_t max_sx = width_ - 2;
    const uint32_t max_sy = height_ - 2;

    for (uint32_t dy = 0; dy < dst_h; dy++) {
        uint32_t sy = std::min(max_sy, (dy * height_) / dst_h);
        uint8_t *row = rgb + dy * dst_w * 3;
        for (uint32_t dx = 0; dx < dst_w; dx++) {
            uint32_t sx = std::min(max_sx, (dx * width_) / dst_w);
            sample_bayer_rgb(raw, bytesperline_, sx, sy, bayer_,
                             rg, gg, bg, gamma_lut_,
                             row[dx * 3 + 0], row[dx * 3 + 1], row[dx * 3 + 2]);
        }
    }
}

size_t CamssPipeline::encodeRgbToJpeg(const uint8_t *rgb, uint32_t w, uint32_t h,
                                      int quality, uint8_t *dst, size_t dst_cap) {
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    unsigned char *mem = nullptr;
    unsigned long mem_size = 0;
    jpeg_mem_dest(&cinfo, &mem, &mem_size);

    cinfo.image_width = w;
    cinfo.image_height = h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, std::clamp(quality, 50, 98), TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<JSAMPROW>(rgb + cinfo.next_scanline * w * 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);

    size_t out_len = 0;
    if (mem && mem_size <= dst_cap) {
        memcpy(dst, mem, mem_size);
        out_len = static_cast<size_t>(mem_size);
    }
    if (mem)
        free(mem);
    jpeg_destroy_compress(&cinfo);
    return out_len;
}

} // namespace pipa
