#define LOG_TAG "CameraPipa"

#include "camss_pipeline.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <hardware/camera3.h>
#include <hardware/camera_common.h>
#include <hardware/gralloc.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <log/log.h>
#include <memory>
#include <mutex>
#include <queue>
#include <sync/sync.h>
#include <system/camera_metadata.h>
#include <system/graphics.h>
#include <thread>
#include <ui/GraphicBufferMapper.h>
#include <ui/Rect.h>
#include <unistd.h>
#include <vector>

namespace pipa {

static const SensorSpec kSensors[] = {
    {
        .entity_name = "ov13b10 20-0010",
        .csiphy_name = "msm_csiphy1",
        .csid_name = "msm_csid0",
        .rdi_name = "msm_vfe0_rdi0",
        .video_name = "msm_vfe0_video0",
        .mbus_code = MEDIA_BUS_FMT_SGRBG10_1X10,
        .pixfmt_packed = V4L2_PIX_FMT_SGRBG10P,
        .bayer = BayerOrder::GRBG,
        .facing = CAMERA_FACING_BACK,
        .orientation = 90,
    },
    {
        .entity_name = "hi846 23-0020",
        .csiphy_name = "msm_csiphy4",
        .csid_name = "msm_csid1",
        .rdi_name = "msm_vfe1_rdi0",
        .video_name = "msm_vfe1_video0",
        .mbus_code = MEDIA_BUS_FMT_SGBRG10_1X10,
        .pixfmt_packed = V4L2_PIX_FMT_SGBRG10P,
        .bayer = BayerOrder::GBRG,
        .facing = CAMERA_FACING_FRONT,
        .orientation = 270,
    },
};

static constexpr int kNumCameras = 2;
static constexpr int32_t kMaxJpegSize = 8 * 1024 * 1024;

static void addTag(camera_metadata_t *meta, uint32_t tag, const void *data, size_t count) {
    if (add_camera_metadata_entry(meta, tag, data, count) != 0) {
        ALOGW("Failed to add metadata tag 0x%x", tag);
    }
}

static camera_metadata_t *buildStaticCharacteristics(int id) {
    camera_metadata_t *m = allocate_camera_metadata(128, 8192);
    if (!m)
        return nullptr;

    const auto &spec = kSensors[id];
    const uint8_t hw_level = ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LEGACY;
    addTag(m, ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, &hw_level, 1);

    const uint8_t facing = (spec.facing == CAMERA_FACING_BACK)
                               ? ANDROID_LENS_FACING_BACK
                               : ANDROID_LENS_FACING_FRONT;
    addTag(m, ANDROID_LENS_FACING, &facing, 1);

    const int32_t orientation = spec.orientation;
    addTag(m, ANDROID_SENSOR_ORIENTATION, &orientation, 1);

    const uint8_t flash_avail = ANDROID_FLASH_INFO_AVAILABLE_FALSE;
    addTag(m, ANDROID_FLASH_INFO_AVAILABLE, &flash_avail, 1);

    // Capabilities
    const uint8_t caps[] = { ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE };
    addTag(m, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, caps, sizeof(caps));

    const int32_t max_streams[] = { 0, 2, 1 }; // raw, proc, procStalling
    addTag(m, ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, max_streams, 3);
    const int32_t pipeline_depth = 4;
    addTag(m, ANDROID_REQUEST_PIPELINE_MAX_DEPTH, &pipeline_depth, 1);
    const int32_t partial_count = 1;
    addTag(m, ANDROID_REQUEST_PARTIAL_RESULT_COUNT, &partial_count, 1);

    // AE
    const uint8_t ae_modes[] = { ANDROID_CONTROL_AE_MODE_OFF, ANDROID_CONTROL_AE_MODE_ON };
    addTag(m, ANDROID_CONTROL_AE_AVAILABLE_MODES, ae_modes, sizeof(ae_modes));
    const uint8_t ab_modes[] = { ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF,
                                 ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO };
    addTag(m, ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, ab_modes, sizeof(ab_modes));
    const int32_t fps_ranges[] = { 15, 30, 30, 30 };
    addTag(m, ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, fps_ranges, 4);
    const int32_t ae_comp_range[] = { 0, 0 };
    addTag(m, ANDROID_CONTROL_AE_COMPENSATION_RANGE, ae_comp_range, 2);
    const camera_metadata_rational_t ae_comp_step = { 1, 1 };
    addTag(m, ANDROID_CONTROL_AE_COMPENSATION_STEP, &ae_comp_step, 1);
    const uint8_t ae_lock = ANDROID_CONTROL_AE_LOCK_AVAILABLE_FALSE;
    addTag(m, ANDROID_CONTROL_AE_LOCK_AVAILABLE, &ae_lock, 1);

    // AWB
    const uint8_t awb_modes[] = { ANDROID_CONTROL_AWB_MODE_AUTO };
    addTag(m, ANDROID_CONTROL_AWB_AVAILABLE_MODES, awb_modes, sizeof(awb_modes));
    const uint8_t awb_lock = ANDROID_CONTROL_AWB_LOCK_AVAILABLE_FALSE;
    addTag(m, ANDROID_CONTROL_AWB_LOCK_AVAILABLE, &awb_lock, 1);

    // AF (fixed focus)
    const uint8_t af_modes[] = { ANDROID_CONTROL_AF_MODE_OFF };
    addTag(m, ANDROID_CONTROL_AF_AVAILABLE_MODES, af_modes, sizeof(af_modes));
    const float min_focus = 0.0f;
    addTag(m, ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &min_focus, 1);
    const float focal_len = (id == 0) ? 3.5f : 2.5f;
    addTag(m, ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, &focal_len, 1);
    const float aperture = 2.2f;
    addTag(m, ANDROID_LENS_INFO_AVAILABLE_APERTURES, &aperture, 1);
    const float filter_density = 0.0f;
    addTag(m, ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, &filter_density, 1);
    const uint8_t ois = ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF;
    addTag(m, ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION, &ois, 1);

    // Control modes / effects / scene / stabilization
    const uint8_t avail_modes[] = { ANDROID_CONTROL_MODE_OFF, ANDROID_CONTROL_MODE_AUTO };
    addTag(m, ANDROID_CONTROL_AVAILABLE_MODES, avail_modes, sizeof(avail_modes));
    const uint8_t scene_modes[] = { ANDROID_CONTROL_SCENE_MODE_DISABLED };
    addTag(m, ANDROID_CONTROL_AVAILABLE_SCENE_MODES, scene_modes, sizeof(scene_modes));
    const uint8_t effects[] = { ANDROID_CONTROL_EFFECT_MODE_OFF };
    addTag(m, ANDROID_CONTROL_AVAILABLE_EFFECTS, effects, sizeof(effects));
    const uint8_t vstab[] = { ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF };
    addTag(m, ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, vstab, sizeof(vstab));
    const int32_t max_regions[] = { 0, 0, 0 };
    addTag(m, ANDROID_CONTROL_MAX_REGIONS, max_regions, 3);

    // Sensor array info
    const int32_t sensor_w = (id == 0) ? 4160 : 1280;
    const int32_t sensor_h = (id == 0) ? 3120 : 720;
    const int32_t active_array[] = { 0, 0, sensor_w, sensor_h };
    addTag(m, ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, active_array, 4);
    const int32_t pixel_array[] = { sensor_w, sensor_h };
    addTag(m, ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, pixel_array, 2);
    const float phys_size[] = { 4.8f, 3.6f };
    addTag(m, ANDROID_SENSOR_INFO_PHYSICAL_SIZE, phys_size, 2);
    const uint8_t ts_src = ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN;
    addTag(m, ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, &ts_src, 1);
    const int32_t max_face = 0;
    addTag(m, ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, &max_face, 1);
    const uint8_t face_modes[] = { ANDROID_STATISTICS_FACE_DETECT_MODE_OFF };
    addTag(m, ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, face_modes, 1);
    const uint8_t noise_modes[] = { ANDROID_NOISE_REDUCTION_MODE_OFF };
    addTag(m, ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, noise_modes, 1);
    const uint8_t ab_corr = ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF;
    addTag(m, ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES, &ab_corr, 1);
    const float max_zoom = 1.0f;
    addTag(m, ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, &max_zoom, 1);
    const uint8_t crop_type = ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY;
    addTag(m, ANDROID_SCALER_CROPPING_TYPE, &crop_type, 1);
    const int64_t sync_max_latency = ANDROID_SYNC_MAX_LATENCY_UNKNOWN;
    addTag(m, ANDROID_SYNC_MAX_LATENCY, &sync_max_latency, 1);

    // JPEG
    addTag(m, ANDROID_JPEG_MAX_SIZE, &kMaxJpegSize, 1);
    const int32_t thumb_sizes[] = { 0, 0, 320, 240 };
    addTag(m, ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, thumb_sizes, 4);

    // Stream configurations: (format, w, h, OUTPUT)
    std::vector<int32_t> cfgs;
    std::vector<int64_t> min_durs;
    std::vector<int64_t> stall_durs;
    auto pushSize = [&](int32_t fmt, int32_t w, int32_t h, int64_t min_ns, int64_t stall_ns) {
        cfgs.push_back(fmt);
        cfgs.push_back(w);
        cfgs.push_back(h);
        cfgs.push_back(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT);
        min_durs.push_back(fmt); min_durs.push_back(w); min_durs.push_back(h); min_durs.push_back(min_ns);
        stall_durs.push_back(fmt); stall_durs.push_back(w); stall_durs.push_back(h); stall_durs.push_back(stall_ns);
    };

    const int32_t fmts[] = {
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED,
        HAL_PIXEL_FORMAT_YCbCr_420_888,
        HAL_PIXEL_FORMAT_RGBA_8888,
        HAL_PIXEL_FORMAT_BLOB,
    };
    const int64_t dur30 = 33333333LL;
    for (int32_t fmt : fmts) {
        int64_t stall = (fmt == HAL_PIXEL_FORMAT_BLOB) ? 50000000LL : 0LL;
        if (id == 0) {
            if (fmt == HAL_PIXEL_FORMAT_BLOB) {
                pushSize(fmt, 4160, 3120, dur30, stall);
                pushSize(fmt, 4160, 2340, dur30, stall);
            }
            pushSize(fmt, 2104, 1560, dur30, stall);
            pushSize(fmt, 1280, 960, dur30, stall);
        }
        pushSize(fmt, 1280, 720, dur30, stall);
        pushSize(fmt, 640, 480, dur30, stall);
    }
    addTag(m, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, cfgs.data(), cfgs.size());
    addTag(m, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, min_durs.data(), min_durs.size());
    addTag(m, ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stall_durs.data(), stall_durs.size());

    const int32_t avail_req_keys[] = {
        ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AF_MODE,
        ANDROID_CONTROL_AWB_MODE,
        ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_MODE,
        ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_ORIENTATION,
    };
    addTag(m, ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, avail_req_keys,
           sizeof(avail_req_keys) / sizeof(avail_req_keys[0]));

    const int32_t avail_res_keys[] = {
        ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_STATE,
        ANDROID_CONTROL_AF_MODE,
        ANDROID_CONTROL_AF_STATE,
        ANDROID_CONTROL_AWB_MODE,
        ANDROID_CONTROL_AWB_STATE,
        ANDROID_CONTROL_MODE,
        ANDROID_SENSOR_TIMESTAMP,
        ANDROID_FLASH_STATE,
    };
    addTag(m, ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, avail_res_keys,
           sizeof(avail_res_keys) / sizeof(avail_res_keys[0]));

    return m;
}

static camera_metadata_t *buildDefaultRequestSettings(int template_type) {
    camera_metadata_t *m = allocate_camera_metadata(32, 1024);
    if (!m)
        return nullptr;

    const uint8_t ctrl_mode = ANDROID_CONTROL_MODE_AUTO;
    const uint8_t ae_mode = ANDROID_CONTROL_AE_MODE_ON;
    const uint8_t awb_mode = ANDROID_CONTROL_AWB_MODE_AUTO;
    const uint8_t af_mode = ANDROID_CONTROL_AF_MODE_OFF;
    const uint8_t flash_mode = ANDROID_FLASH_MODE_OFF;
    const int32_t fps_range[] = { 15, 30 };
    const uint8_t jpeg_q = 90;
    const int32_t jpeg_o = 0;

    uint8_t intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    if (template_type == CAMERA3_TEMPLATE_STILL_CAPTURE)
        intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
    else if (template_type == CAMERA3_TEMPLATE_VIDEO_RECORD)
        intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
    else if (template_type == CAMERA3_TEMPLATE_VIDEO_SNAPSHOT)
        intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;

    addTag(m, ANDROID_CONTROL_MODE, &ctrl_mode, 1);
    addTag(m, ANDROID_CONTROL_AE_MODE, &ae_mode, 1);
    addTag(m, ANDROID_CONTROL_AWB_MODE, &awb_mode, 1);
    addTag(m, ANDROID_CONTROL_AF_MODE, &af_mode, 1);
    addTag(m, ANDROID_FLASH_MODE, &flash_mode, 1);
    addTag(m, ANDROID_CONTROL_AE_TARGET_FPS_RANGE, fps_range, 2);
    addTag(m, ANDROID_CONTROL_CAPTURE_INTENT, &intent, 1);
    addTag(m, ANDROID_JPEG_QUALITY, &jpeg_q, 1);
    addTag(m, ANDROID_JPEG_ORIENTATION, &jpeg_o, 1);
    return m;
}

class PipaCameraDevice {
public:
    explicit PipaCameraDevice(int id) : id_(id) {
        memset(&device_, 0, sizeof(device_));
        device_.common.tag = HARDWARE_DEVICE_TAG;
        device_.common.version = CAMERA_DEVICE_API_VERSION_3_5;
        device_.common.close = closeDevice;
        device_.ops = &kOps;
        device_.priv = this;
        static_meta_ = buildStaticCharacteristics(id);
    }

    ~PipaCameraDevice() {
        stopWorker();
        pipeline_.stop();
        if (static_meta_) {
            free_camera_metadata(static_meta_);
            static_meta_ = nullptr;
        }
        for (int i = 0; i < CAMERA3_TEMPLATE_COUNT; i++) {
            if (templates_[i]) {
                free_camera_metadata(templates_[i]);
                templates_[i] = nullptr;
            }
        }
    }

    camera3_device_t *device() { return &device_; }

private:
    struct PendingRequest {
        uint32_t frame_number = 0;
        std::vector<camera3_stream_buffer_t> outputs;
        uint8_t jpeg_quality = 90;
    };

    static PipaCameraDevice *self(const camera3_device_t *d) {
        return reinterpret_cast<PipaCameraDevice *>(d->priv);
    }

    int initialize(const camera3_callback_ops_t *cb) {
        callbacks_ = cb;
        return 0;
    }

    int configureStreams(camera3_stream_configuration_t *list) {
        if (!list || list->num_streams == 0 || !list->streams)
            return -EINVAL;

        stopWorker();
        pipeline_.stop();

        bool need_4x3 = false;
        uint32_t max_w = 0;
        for (uint32_t i = 0; i < list->num_streams; i++) {
            camera3_stream_t *s = list->streams[i];
            if (s->stream_type != CAMERA3_STREAM_OUTPUT) {
                ALOGE("Unsupported stream_type %d", s->stream_type);
                return -EINVAL;
            }
            if (s->format != HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED &&
                s->format != HAL_PIXEL_FORMAT_YCbCr_420_888 &&
                s->format != HAL_PIXEL_FORMAT_RGBA_8888 &&
                s->format != HAL_PIXEL_FORMAT_BLOB) {
                ALOGE("Unsupported format 0x%x", s->format);
                return -EINVAL;
            }
            ALOGI("cam%d stream[%u]: fmt=0x%x %ux%u usage=0x%x",
                  id_, i, s->format, s->width, s->height, s->usage);
            if (s->format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED) {
                // Ensure qdgralloc maps IMPLEMENTATION_DEFINED (0x22) to a concrete
                // camera preview format even when COMPOSER_OVERLAY is not set.
                s->usage |= GRALLOC_USAGE_HW_CAMERA_WRITE;
            }
            s->usage |= GRALLOC_USAGE_SW_WRITE_OFTEN;
            s->max_buffers = 4;
            if (s->width * 3 == s->height * 4)
                need_4x3 = true;
            if (s->width > max_w)
                max_w = s->width;
        }

        // Choose verified sensor mode matching requested resolution and aspect ratio.
        uint32_t sw = 1280, sh = 720;
        if (id_ == 0) {
            if (max_w > 2104) {
                if (need_4x3) {
                    sw = 4160; sh = 3120; // ov13b10 13MP 4:3 @ 30fps
                } else {
                    sw = 4160; sh = 2340; // ov13b10 9.7MP 16:9 @ 30fps
                }
            } else if (need_4x3) {
                sw = 2104; sh = 1560; // ov13b10 4:3 @ 60fps
            } else {
                sw = 1364; sh = 768;  // ov13b10 16:9 @ 120fps
            }
        } else {
            sw = 1280; sh = 720;      // hi846 @ 90fps
        }

        if (!pipeline_.start(kSensors[id_], sw, sh)) {
            ALOGW("CAMSS start failed for camera %d (%ux%u), retrying after 150ms", id_, sw, sh);
            usleep(150000);
            if (!pipeline_.start(kSensors[id_], sw, sh)) {
                ALOGE("Failed to start CAMSS pipeline for camera %d (%ux%u)", id_, sw, sh);
                return -ENODEV;
            }
        }

        startWorker();
        ALOGI("Configured camera %d (%u streams, sensor %ux%u)", id_, list->num_streams, sw, sh);
        return 0;
    }

    const camera_metadata_t *constructDefaultRequestSettings(int type) {
        if (type < 0 || type >= CAMERA3_TEMPLATE_COUNT)
            return nullptr;
        if (!templates_[type]) {
            templates_[type] = buildDefaultRequestSettings(type);
        }
        return templates_[type];
    }

    int processCaptureRequest(camera3_capture_request_t *req) {
        if (!req || req->num_output_buffers == 0 || !req->output_buffers)
            return -EINVAL;

        PendingRequest p;
        p.frame_number = req->frame_number;
        p.outputs.assign(req->output_buffers, req->output_buffers + req->num_output_buffers);
        if (req->settings) {
            camera_metadata_ro_entry_t e;
            if (find_camera_metadata_ro_entry(req->settings, ANDROID_JPEG_QUALITY, &e) == 0 && e.count > 0) {
                p.jpeg_quality = e.data.u8[0];
            }
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            queue_.push(std::move(p));
        }
        cv_.notify_one();
        return 0;
    }

    void flush() {
        pipeline_.requestAbort();
        std::vector<PendingRequest> to_err;
        {
            std::unique_lock<std::mutex> lk(mu_);
            while (!queue_.empty()) {
                to_err.push_back(std::move(queue_.front()));
                queue_.pop();
            }
        }
        for (const auto &p : to_err) {
            completeWithError(p);
        }
        {
            std::unique_lock<std::mutex> lk(mu_);
            idle_cv_.wait(lk, [this]() { return !in_flight_; });
        }
        pipeline_.clearAbort();
    }

    void startWorker() {
        pipeline_.clearAbort();
        {
            std::lock_guard<std::mutex> lk(mu_);
            worker_running_ = true;
            in_flight_ = false;
        }
        worker_ = std::thread([this]() { workerLoop(); });
    }

    void stopWorker() {
        pipeline_.requestAbort();
        {
            std::lock_guard<std::mutex> lk(mu_);
            worker_running_ = false;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        std::vector<PendingRequest> to_err;
        {
            std::lock_guard<std::mutex> lk(mu_);
            while (!queue_.empty()) {
                to_err.push_back(std::move(queue_.front()));
                queue_.pop();
            }
            in_flight_ = false;
        }
        for (const auto &p : to_err) {
            completeWithError(p);
        }
    }

    void completeWithError(const PendingRequest &p) {
        if (!callbacks_)
            return;
        // Notify CAMERA3_MSG_ERROR_REQUEST so Camera3Device does not hang in
        // waitUntilDrainedLocked() waiting for missing result metadata.
        camera3_notify_msg_t msg;
        memset(&msg, 0, sizeof(msg));
        msg.type = CAMERA3_MSG_ERROR;
        msg.message.error.frame_number = p.frame_number;
        msg.message.error.error_stream = nullptr;
        msg.message.error.error_code = CAMERA3_MSG_ERROR_REQUEST;
        callbacks_->notify(callbacks_, &msg);

        std::vector<camera3_stream_buffer_t> out = p.outputs;
        for (auto &b : out) {
            if (b.acquire_fence >= 0) {
                close(b.acquire_fence);
                b.acquire_fence = -1;
            }
            b.status = CAMERA3_BUFFER_STATUS_ERROR;
            b.release_fence = -1;
        }
        camera3_capture_result_t res;
        memset(&res, 0, sizeof(res));
        res.frame_number = p.frame_number;
        res.num_output_buffers = static_cast<uint32_t>(out.size());
        res.output_buffers = out.data();
        res.partial_result = 0;
        callbacks_->process_capture_result(callbacks_, &res);
    }

    void workerLoop() {
        std::vector<uint8_t> raw;
        std::vector<uint8_t> rgb;
        bool logged_ycbcr = false;
        bool logged_fb = false;
        auto &mapper = android::GraphicBufferMapper::get();

        while (true) {
            PendingRequest p;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this]() { return !worker_running_ || !queue_.empty(); });
                if (!worker_running_)
                    break;
                p = std::move(queue_.front());
                queue_.pop();
                in_flight_ = true;
            }

            uint64_t ts_ns = pipeline_.captureRawFrame(raw);
            if (ts_ns == 0 || raw.empty()) {
                completeWithError(p);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    in_flight_ = false;
                }
                idle_cv_.notify_all();
                continue;
            }
            pipeline_.updateAutoExposureAndWb(raw.data());

            // Shutter notify
            camera3_notify_msg_t msg;
            memset(&msg, 0, sizeof(msg));
            msg.type = CAMERA3_MSG_SHUTTER;
            msg.message.shutter.frame_number = p.frame_number;
            msg.message.shutter.timestamp = ts_ns;
            callbacks_->notify(callbacks_, &msg);

            for (auto &sb : p.outputs) {
                if (sb.acquire_fence >= 0) {
                    sync_wait(sb.acquire_fence, 1000);
                    close(sb.acquire_fence);
                    sb.acquire_fence = -1;
                }
                sb.release_fence = -1;
                sb.status = CAMERA3_BUFFER_STATUS_ERROR;

                if (!sb.buffer || !*sb.buffer || !sb.stream)
                    continue;

                const uint32_t w = sb.stream->width;
                const uint32_t h = sb.stream->height;
                const int fmt = sb.stream->format;
                const android::Rect bounds(w, h);

                if (fmt == HAL_PIXEL_FORMAT_YCbCr_420_888 ||
                    fmt == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED) {
                    android_ycbcr ycbcr;
                    memset(&ycbcr, 0, sizeof(ycbcr));
                    android::status_t lret = mapper.lockYCbCr(
                        *sb.buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, bounds, &ycbcr);
                    if (lret == 0 && ycbcr.y != nullptr) {
                        if (!logged_ycbcr) {
                            ALOGI("cam%d YCbCr locked: %ux%u y=%p cb=%p cr=%p ys=%zu cs=%zu step=%zu",
                                  id_, w, h, ycbcr.y, ycbcr.cb, ycbcr.cr,
                                  ycbcr.ystride, ycbcr.cstride, ycbcr.chroma_step);
                            logged_ycbcr = true;
                        }
                        pipeline_.convertRawToYCbCr(
                            raw.data(),
                            static_cast<uint8_t *>(ycbcr.y), ycbcr.ystride,
                            static_cast<uint8_t *>(ycbcr.cb),
                            static_cast<uint8_t *>(ycbcr.cr),
                            ycbcr.cstride, ycbcr.chroma_step, w, h);
                        mapper.unlock(*sb.buffer);
                        sb.status = CAMERA3_BUFFER_STATUS_OK;
                    } else {
                        if (lret == 0) {
                            mapper.unlock(*sb.buffer);
                        }
                        if (!logged_fb) {
                            ALOGW("cam%d lockYCbCr unusable (ret=%d y=%p), falling back to RGBA lock",
                                  id_, lret, ycbcr.y);
                            logged_fb = true;
                        }
                        auto locked = mapper.lock(
                            *sb.buffer, static_cast<int64_t>(GRALLOC_USAGE_SW_WRITE_OFTEN), bounds);
                        if (locked.has_value() && locked->address) {
                            uint32_t stride_bytes = (locked->bytesPerStride > 0)
                                                        ? static_cast<uint32_t>(locked->bytesPerStride)
                                                        : (w * 4);
                            pipeline_.convertRawToRgba(
                                raw.data(), static_cast<uint8_t *>(locked->address), stride_bytes, w, h);
                            mapper.unlock(*sb.buffer);
                            sb.status = CAMERA3_BUFFER_STATUS_OK;
                        }
                    }
                } else if (fmt == HAL_PIXEL_FORMAT_RGBA_8888) {
                    auto locked = mapper.lock(
                        *sb.buffer, static_cast<int64_t>(GRALLOC_USAGE_SW_WRITE_OFTEN), bounds);
                    if (locked.has_value() && locked->address) {
                        uint32_t stride_bytes = (locked->bytesPerStride > 0)
                                                    ? static_cast<uint32_t>(locked->bytesPerStride)
                                                    : (w * 4);
                        pipeline_.convertRawToRgba(
                            raw.data(), static_cast<uint8_t *>(locked->address), stride_bytes, w, h);
                        mapper.unlock(*sb.buffer);
                        sb.status = CAMERA3_BUFFER_STATUS_OK;
                    }
                } else if (fmt == HAL_PIXEL_FORMAT_BLOB) {
                    const android::Rect blob_bounds(kMaxJpegSize, 1);
                    auto locked = mapper.lock(
                        *sb.buffer, static_cast<int64_t>(GRALLOC_USAGE_SW_WRITE_OFTEN), blob_bounds);
                    void *ptr = locked.has_value() ? locked->address : nullptr;
                    if (!ptr) {
                        android::status_t lret = mapper.lock(
                            *sb.buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, blob_bounds, &ptr);
                        if (lret != 0 || !ptr) {
                            ALOGE("cam%d BLOB lock failed: ret=%d %ux%u", id_, lret, w, h);
                        }
                    }
                    if (ptr) {
                        rgb.resize(static_cast<size_t>(w) * h * 3);
                        pipeline_.convertRawToRgb24(raw.data(), rgb.data(), w, h);
                        size_t max_payload = kMaxJpegSize - sizeof(camera3_jpeg_blob_t);
                        size_t jpg_len = CamssPipeline::encodeRgbToJpeg(
                            rgb.data(), w, h, p.jpeg_quality, static_cast<uint8_t *>(ptr), max_payload);
                        if (jpg_len > 0) {
                            auto *blob = reinterpret_cast<camera3_jpeg_blob_t *>(
                                static_cast<uint8_t *>(ptr) + kMaxJpegSize - sizeof(camera3_jpeg_blob_t));
                            blob->jpeg_blob_id = CAMERA3_JPEG_BLOB_ID;
                            blob->jpeg_size = static_cast<uint32_t>(jpg_len);
                            sb.status = CAMERA3_BUFFER_STATUS_OK;
                            ALOGI("cam%d BLOB JPEG encoded: %ux%u q=%u size=%zu",
                                  id_, w, h, p.jpeg_quality, jpg_len);
                        } else {
                            ALOGE("cam%d BLOB JPEG encode failed: %ux%u q=%u", id_, w, h, p.jpeg_quality);
                        }
                        mapper.unlock(*sb.buffer);
                    }
                }
            }

            camera_metadata_t *res_meta = allocate_camera_metadata(16, 512);
            if (res_meta) {
                const uint8_t ae_state = ANDROID_CONTROL_AE_STATE_CONVERGED;
                const uint8_t awb_state = ANDROID_CONTROL_AWB_STATE_CONVERGED;
                const uint8_t af_state = ANDROID_CONTROL_AF_STATE_INACTIVE;
                const uint8_t flash_state = ANDROID_FLASH_STATE_UNAVAILABLE;
                const int64_t ts = static_cast<int64_t>(ts_ns);
                addTag(res_meta, ANDROID_CONTROL_AE_STATE, &ae_state, 1);
                addTag(res_meta, ANDROID_CONTROL_AWB_STATE, &awb_state, 1);
                addTag(res_meta, ANDROID_CONTROL_AF_STATE, &af_state, 1);
                addTag(res_meta, ANDROID_FLASH_STATE, &flash_state, 1);
                addTag(res_meta, ANDROID_SENSOR_TIMESTAMP, &ts, 1);
            }

            camera3_capture_result_t res;
            memset(&res, 0, sizeof(res));
            res.frame_number = p.frame_number;
            res.result = res_meta;
            res.num_output_buffers = static_cast<uint32_t>(p.outputs.size());
            res.output_buffers = p.outputs.data();
            res.partial_result = 1;
            callbacks_->process_capture_result(callbacks_, &res);
            if (res_meta)
                free_camera_metadata(res_meta);
            {
                std::lock_guard<std::mutex> lk(mu_);
                in_flight_ = false;
            }
            idle_cv_.notify_all();
        }
    }

    static int closeDevice(hw_device_t *dev) {
        auto *cd = reinterpret_cast<camera3_device_t *>(dev);
        delete self(cd);
        return 0;
    }

    static int opsInit(const camera3_device_t *d, const camera3_callback_ops_t *cb) {
        return self(d)->initialize(cb);
    }
    static int opsConfigureStreams(const camera3_device_t *d, camera3_stream_configuration_t *l) {
        return self(d)->configureStreams(l);
    }
    static const camera_metadata_t *opsDefaultReq(const camera3_device_t *d, int type) {
        return self(d)->constructDefaultRequestSettings(type);
    }
    static int opsProcessReq(const camera3_device_t *d, camera3_capture_request_t *req) {
        return self(d)->processCaptureRequest(req);
    }
    static void opsDump(const camera3_device_t *, int) {}
    static int opsFlush(const camera3_device_t *d) {
        self(d)->flush();
        return 0;
    }

    static camera3_device_ops_t kOps;

    int id_;
    camera3_device_t device_;
    const camera3_callback_ops_t *callbacks_ = nullptr;
    camera_metadata_t *static_meta_ = nullptr;
    camera_metadata_t *templates_[CAMERA3_TEMPLATE_COUNT] = {};
    CamssPipeline pipeline_;

    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    std::queue<PendingRequest> queue_;
    std::thread worker_;
    bool worker_running_ = false;
    bool in_flight_ = false;
};

camera3_device_ops_t PipaCameraDevice::kOps = {
    .initialize = PipaCameraDevice::opsInit,
    .configure_streams = PipaCameraDevice::opsConfigureStreams,
    .register_stream_buffers = nullptr,
    .construct_default_request_settings = PipaCameraDevice::opsDefaultReq,
    .process_capture_request = PipaCameraDevice::opsProcessReq,
    .get_metadata_vendor_tag_ops = nullptr,
    .dump = PipaCameraDevice::opsDump,
    .flush = PipaCameraDevice::opsFlush,
    .signal_stream_flush = nullptr,
    .is_reconfiguration_required = nullptr,
    .reserved = {nullptr},
};

static camera_metadata_t *g_static_info[kNumCameras] = {};
static std::mutex g_info_mu;

static int get_number_of_cameras() {
    return kNumCameras;
}

static int get_camera_info(int camera_id, struct camera_info *info) {
    if (camera_id < 0 || camera_id >= kNumCameras || !info)
        return -EINVAL;
    std::lock_guard<std::mutex> lk(g_info_mu);
    if (!g_static_info[camera_id]) {
        g_static_info[camera_id] = buildStaticCharacteristics(camera_id);
    }
    info->facing = kSensors[camera_id].facing;
    info->orientation = kSensors[camera_id].orientation;
    info->device_version = CAMERA_DEVICE_API_VERSION_3_5;
    info->static_camera_characteristics = g_static_info[camera_id];
    info->resource_cost = 50;
    info->conflicting_devices = nullptr;
    info->conflicting_devices_length = 0;
    return 0;
}

static int set_callbacks(const camera_module_callbacks_t *) {
    return 0;
}

static void get_vendor_tag_ops(vendor_tag_ops_t *) {}

static int open_camera(const struct hw_module_t *module, const char *id,
                       struct hw_device_t **device) {
    if (!id || !device)
        return -EINVAL;
    int cam_id = atoi(id);
    if (cam_id < 0 || cam_id >= kNumCameras)
        return -EINVAL;

    auto *dev = new PipaCameraDevice(cam_id);
    dev->device()->common.module = const_cast<hw_module_t *>(module);
    *device = &dev->device()->common;
    ALOGI("Opened camera %d (%s)", cam_id, kSensors[cam_id].entity_name);
    return 0;
}

static struct hw_module_methods_t g_module_methods = {
    .open = open_camera,
};

} // namespace pipa

extern "C" {

camera_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = CAMERA_MODULE_API_VERSION_2_4,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = CAMERA_HARDWARE_MODULE_ID,
        .name = "Xiaomi Pad 6 CAMSS Camera HAL",
        .author = "pipa-6.18",
        .methods = &pipa::g_module_methods,
        .dso = nullptr,
        .reserved = {0},
    },
    .get_number_of_cameras = pipa::get_number_of_cameras,
    .get_camera_info = pipa::get_camera_info,
    .set_callbacks = pipa::set_callbacks,
    .get_vendor_tag_ops = pipa::get_vendor_tag_ops,
    .open_legacy = nullptr,
    .set_torch_mode = nullptr,
    .init = nullptr,
    .reserved = {0},
};

} // extern "C"
