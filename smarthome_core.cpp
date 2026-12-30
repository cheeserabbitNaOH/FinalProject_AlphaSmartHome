/*
 * 期末專案：阿爾法智慧宅「夜幕守護計畫」核心引擎 (smarthome_core)
 *
 * 對應六大評分項目：
 *  項目一 (10%)：GUI 中控介面 (http://localhost:8080) — 5 種情境快捷鍵、密碼輸入框、數位訊號輸出面板
 *  項目二 (10%)：雙人協同機制 — 中控台輸密碼 + 手機網頁 (/mobile) 按 Authorize + auth_poll_thread 輪詢後發送 ioctl
 *  項目三 (15%)：GPIO 4 顆 LED 閃爍/恆亮 + 多執行緒 (任務平行 5 執行緒 + 資料平行 2 影像工作執行緒) + Mutex 保護
 *  項目四 (15%)：透過核心驅動讀取 MCP3008 光敏電阻數值，依日夜亮度自動調光與切換夜間警戒
 *  項目五 (20%)：CSI/USB Camera 即時嵌入 GUI + TensorRT YOLOv8n-Pose + 動態偵測 + 特定顏色識別證辨識
 *  項目六 (20%)：整合 /dev/smarthome 核心驅動，透過 ioctl 紀錄黑盒子並以 read() 讀取顯示操作歷史紀錄
 *
 * 編譯：make all
 * 執行：
 *   sudo insmod smarthome_drv/smarthome_drv.ko
 *   sudo ./smarthome_core yolov8n-pose.engine          # CSI 相機
 *   sudo ./smarthome_core yolov8n-pose.engine --usb    # USB 相機
 */

#include "yolo_pose_trt.hpp"
#include "web_ui.hpp"
#include "smarthome_drv/smarthome_ioctl.h"

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <gst/gst.h>
#include <gst/app/gstappsink.h>

#include <pthread.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

/* ============================ 全域狀態與互斥鎖 ============================ */

static std::atomic<int> g_running(1);
static int g_drv_fd = -1;
static std::string g_pipeline_str;
static int g_http_port = 8080;
static int g_dark_thresh = 512;
static bool g_dark_below = false;
static bool g_trt_loaded = false;
static YoloPoseTRT g_detector;

/* 效能與頻寬節流參數（可透過環境變數覆蓋） */
static int g_ai_max_fps = 6;
static int g_stream_max_fps = 5;
static int g_jpeg_quality = 55;
static int g_stream_width = 480;
static std::atomic<int> g_stream_clients(0);
static const int kMaxStreamClients = 4;
static std::atomic<int> g_http_workers(0);
static const int kMaxHttpWorkers = 16;

/* 原始攝影機影格保護 */
static pthread_mutex_t g_frame_mtx = PTHREAD_MUTEX_INITIALIZER;
static cv::Mat g_raw_frame;
static uint64_t g_raw_seq = 0;

/* MJPEG / 即時單幀輸出緩衝保護 */
static pthread_mutex_t g_jpeg_mtx = PTHREAD_MUTEX_INITIALIZER;
static std::vector<uchar> g_jpeg_buf;
static uint64_t g_jpeg_seq = 0;
static int64_t g_jpeg_ts_ms = 0;
static std::atomic<int64_t> g_last_frame_req_ms(0);
static const int64_t kFrameViewerTimeoutMs = 4000;

static int64_t now_steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

static bool has_active_viewer() {
    if (g_stream_clients.load() > 0) return true;
    int64_t last_ms = g_last_frame_req_ms.load();
    return (last_ms > 0) && ((now_steady_ms() - last_ms) <= kFrameViewerTimeoutMs);
}

/* 智慧宅系統共享狀態保護 */
struct SmartHomeState {
    std::string mode = "HOME";           /* HOME, THEATER, AWAY */
    bool vault_unlocked = false;
    bool alarm = false;

    /* 雙人協同授權狀態 */
    bool pending_auth = false;
    bool remote_authorized = false;
    std::string pending_pwd;
    std::string last_unlock_msg;

    /* 硬體感測與 LED 狀態 */
    int adc = 0;
    bool is_dark = false;
    uint32_t led_solid = 0x1;            /* LED1 綠燈恆亮 */
    uint32_t led_blink = 0x0;

    /* AI 視覺偵測狀態 */
    std::string badge_color = "blue";    /* blue, red, green */
    bool person_found = false;
    bool motion_detected = false;
    bool badge_ok = false;
    float infer_ms = 0.0f;
};

static pthread_mutex_t g_state_mtx = PTHREAD_MUTEX_INITIALIZER;
static SmartHomeState g_state;

/* 核心驅動存取互斥鎖 */
static pthread_mutex_t g_drv_mtx = PTHREAD_MUTEX_INITIALIZER;

static void handle_signal(int) {
    g_running.store(0);
}

static int get_env_int(const char *name, int fallback) {
    const char *v = std::getenv(name);
    if (!v || !*v) return fallback;
    char *end = nullptr;
    long n = std::strtol(v, &end, 10);
    return (end && *end == '\0') ? static_cast<int>(n) : fallback;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static std::string mode_to_label(const std::string &m) {
    if (m == "THEATER") return "劇院模式";
    if (m == "AWAY") return "離家警戒";
    return "回家模式";
}

/* ============================ 核心驅動封裝函式 ============================ */

static void drv_set_leds(uint32_t solid_mask, uint32_t blink_mask) {
    pthread_mutex_lock(&g_drv_mtx);
    if (g_drv_fd >= 0) {
        struct smarthome_led_cfg cfg;
        cfg.solid_mask = solid_mask;
        cfg.blink_mask = blink_mask;
        ioctl(g_drv_fd, SMARTHOME_IOC_SET_LEDS, &cfg);
    }
    pthread_mutex_unlock(&g_drv_mtx);
}

static int drv_read_adc() {
    int32_t adc = 0;
    pthread_mutex_lock(&g_drv_mtx);
    if (g_drv_fd >= 0) {
        ioctl(g_drv_fd, SMARTHOME_IOC_READ_ADC, &adc);
    }
    pthread_mutex_unlock(&g_drv_mtx);
    return static_cast<int>(adc);
}

static void drv_log_event(const char *action, const char *detail) {
    pthread_mutex_lock(&g_drv_mtx);
    if (g_drv_fd >= 0) {
        struct smarthome_log_req req;
        std::memset(&req, 0, sizeof(req));
        std::snprintf(req.action, sizeof(req.action), "%s", action);
        std::snprintf(req.detail, sizeof(req.detail), "%s", detail);
        ioctl(g_drv_fd, SMARTHOME_IOC_LOG_EVENT, &req);
    }
    pthread_mutex_unlock(&g_drv_mtx);
}

static std::string drv_read_blackbox() {
    std::string out;
    pthread_mutex_lock(&g_drv_mtx);
    if (g_drv_fd >= 0) {
        lseek(g_drv_fd, 0, SEEK_SET);
        char buf[8192];
        ssize_t n;
        while ((n = read(g_drv_fd, buf, sizeof(buf) - 1)) > 0) {
            buf[n] = '\0';
            out.append(buf, static_cast<size_t>(n));
        }
    } else {
        out = "[Warning] /dev/smarthome not loaded. Run: sudo insmod smarthome_drv/smarthome_drv.ko\n";
    }
    pthread_mutex_unlock(&g_drv_mtx);
    return out;
}

/* ============================ 資料平行：常駐雙執行緒影像分析池 ============================ */

struct VisionWorkerPool;

struct VisionWorkerCtx {
    VisionWorkerPool *pool;
    int worker_id;
};

struct VisionWorkerPool {
    pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t start_cond = PTHREAD_COND_INITIALIZER;
    pthread_cond_t done_cond = PTHREAD_COND_INITIALIZER;
    pthread_mutex_t acc_mtx = PTHREAD_MUTEX_INITIALIZER;
    pthread_t threads[2];
    VisionWorkerCtx ctx[2];
    int workers_created = 0;
    bool stop = false;
    uint64_t job_id = 0;
    int done_count = 0;

    const cv::Mat *bgr = nullptr;
    const cv::Mat *gray_curr = nullptr;
    const cv::Mat *gray_prev = nullptr;
    std::string badge_color;
    int total_motion_px = 0;
    int total_badge_px = 0;
};

static void *vision_worker_fn(void *arg) {
    VisionWorkerCtx *wctx = static_cast<VisionWorkerCtx *>(arg);
    VisionWorkerPool *pool = wctx->pool;
    uint64_t seen_job = 0;

    for (;;) {
        pthread_mutex_lock(&pool->mtx);
        while (!pool->stop && pool->job_id == seen_job) {
            pthread_cond_wait(&pool->start_cond, &pool->mtx);
        }
        if (pool->stop) {
            pthread_mutex_unlock(&pool->mtx);
            break;
        }
        seen_job = pool->job_id;
        const cv::Mat *bgr = pool->bgr;
        const cv::Mat *gray_curr = pool->gray_curr;
        const cv::Mat *gray_prev = pool->gray_prev;
        std::string badge_color = pool->badge_color;
        pthread_mutex_unlock(&pool->mtx);

        int mid = bgr->rows / 2;
        int y_start = (wctx->worker_id == 0) ? 0 : mid;
        int y_end = (wctx->worker_id == 0) ? mid : bgr->rows;
        cv::Rect roi(0, y_start, bgr->cols, y_end - y_start);

        /* 1. 動態偵測：計算區塊內與前一幀灰階差異 > 25 的像素數 */
        int motion_px = 0;
        if (gray_prev && !gray_prev->empty()) {
            cv::Mat diff, mask;
            cv::absdiff((*gray_curr)(roi), (*gray_prev)(roi), diff);
            cv::threshold(diff, mask, 25, 255, cv::THRESH_BINARY);
            motion_px = cv::countNonZero(mask);
        }

        /* 2. 特定顏色辨識 (HSV)：偵測藍色/紅色/綠色識別證 */
        cv::Mat hsv, cmask;
        cv::cvtColor((*bgr)(roi), hsv, cv::COLOR_BGR2HSV);
        if (badge_color == "red") {
            cv::Mat m1, m2;
            cv::inRange(hsv, cv::Scalar(0, 120, 70), cv::Scalar(10, 255, 255), m1);
            cv::inRange(hsv, cv::Scalar(170, 120, 70), cv::Scalar(180, 255, 255), m2);
            cv::bitwise_or(m1, m2, cmask);
        } else if (badge_color == "green") {
            cv::inRange(hsv, cv::Scalar(38, 80, 60), cv::Scalar(85, 255, 255), cmask);
        } else {
            /* 預設：專屬藍色識別證 */
            cv::inRange(hsv, cv::Scalar(95, 100, 70), cv::Scalar(135, 255, 255), cmask);
        }
        int badge_px = cv::countNonZero(cmask);

        /* 透過互斥鎖累加至共享結果 */
        pthread_mutex_lock(&pool->acc_mtx);
        pool->total_motion_px += motion_px;
        pool->total_badge_px += badge_px;
        pthread_mutex_unlock(&pool->acc_mtx);

        pthread_mutex_lock(&pool->mtx);
        pool->done_count++;
        if (pool->done_count == 2) {
            pthread_cond_signal(&pool->done_cond);
        }
        pthread_mutex_unlock(&pool->mtx);
    }

    return nullptr;
}

static void vision_pool_stop(VisionWorkerPool &pool) {
    pthread_mutex_lock(&pool.mtx);
    pool.stop = true;
    pthread_cond_broadcast(&pool.start_cond);
    pthread_mutex_unlock(&pool.mtx);

    for (int i = 0; i < pool.workers_created; ++i) {
        pthread_join(pool.threads[i], nullptr);
    }
    pool.workers_created = 0;
    pthread_mutex_destroy(&pool.acc_mtx);
    pthread_cond_destroy(&pool.done_cond);
    pthread_cond_destroy(&pool.start_cond);
    pthread_mutex_destroy(&pool.mtx);
}

static bool vision_pool_start(VisionWorkerPool &pool) {
    for (int i = 0; i < 2; ++i) {
        pool.ctx[i].pool = &pool;
        pool.ctx[i].worker_id = i;
        if (pthread_create(&pool.threads[i], nullptr, vision_worker_fn, &pool.ctx[i]) != 0) {
            std::fprintf(stderr, "[ai_vision_thread] Failed to create vision worker %d\n", i);
            vision_pool_stop(pool);
            return false;
        }
        pool.workers_created++;
    }
    return true;
}

static void vision_pool_dispatch(VisionWorkerPool &pool,
                                 const cv::Mat *bgr,
                                 const cv::Mat *gray_curr,
                                 const cv::Mat *gray_prev,
                                 const std::string &badge_color) {
    pthread_mutex_lock(&pool.mtx);
    pool.bgr = bgr;
    pool.gray_curr = gray_curr;
    pool.gray_prev = gray_prev;
    pool.badge_color = badge_color;
    pool.total_motion_px = 0;
    pool.total_badge_px = 0;
    pool.done_count = 0;
    pool.job_id++;
    pthread_cond_broadcast(&pool.start_cond);
    pthread_mutex_unlock(&pool.mtx);
}

static void vision_pool_wait(VisionWorkerPool &pool, int &motion_px, int &badge_px) {
    pthread_mutex_lock(&pool.mtx);
    while (pool.done_count < 2 && !pool.stop) {
        pthread_cond_wait(&pool.done_cond, &pool.mtx);
    }
    motion_px = pool.total_motion_px;
    badge_px = pool.total_badge_px;
    pthread_mutex_unlock(&pool.mtx);
}

static void draw_skeleton_simple(cv::Mat &img, const Person &p, float kt, float sx, float sy) {
    static const int kPairs[][2] = {
        {L_SHO, L_ELB}, {L_ELB, L_WRI}, {R_SHO, R_ELB}, {R_ELB, R_WRI},
        {L_SHO, R_SHO}, {L_SHO, L_HIP}, {R_SHO, R_HIP}, {L_HIP, R_HIP},
        {L_HIP, L_KNE}, {L_KNE, L_ANK}, {R_HIP, R_KNE}, {R_KNE, R_ANK}
    };
    cv::Rect2f scaled(p.box.x * sx, p.box.y * sy, p.box.width * sx, p.box.height * sy);
    cv::rectangle(img, scaled, cv::Scalar(255, 210, 0), 2);
    for (const auto &pr : kPairs) {
        const Keypoint &a = p.kp[pr[0]], &b = p.kp[pr[1]];
        if (a.conf < kt || b.conf < kt) continue;
        cv::line(img,
                 cv::Point(static_cast<int>(a.x * sx), static_cast<int>(a.y * sy)),
                 cv::Point(static_cast<int>(b.x * sx), static_cast<int>(b.y * sy)),
                 cv::Scalar(0, 255, 120), 2, cv::LINE_AA);
    }
    for (int i = 0; i < NUM_KPT; ++i) {
        if (p.kp[i].conf >= kt) {
            cv::circle(img,
                       cv::Point(static_cast<int>(p.kp[i].x * sx), static_cast<int>(p.kp[i].y * sy)),
                       3, cv::Scalar(0, 0, 255), -1, cv::LINE_AA);
        }
    }
}

/* ============================ 執行緒 1: camera_thread ============================ */

static void *camera_thread_fn(void *) {
    GError *err = nullptr;
    GstElement *pipeline = gst_parse_launch(g_pipeline_str.c_str(), &err);
    if (!pipeline || err) {
        std::fprintf(stderr, "[camera_thread] gst_parse_launch failed: %s\n",
                     err ? err->message : "unknown");
        if (err) g_error_free(err);
        return nullptr;
    }

    GstElement *sink = gst_bin_get_by_name(GST_BIN(pipeline), "frames");
    if (!sink) {
        std::fprintf(stderr, "[camera_thread] appsink 'frames' not found\n");
        gst_object_unref(pipeline);
        return nullptr;
    }

    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    std::printf("[camera_thread] Camera started\n");

    while (g_running.load()) {
        GstSample *sample = gst_app_sink_try_pull_sample(
            GST_APP_SINK(sink), 150 * GST_MSECOND);
        if (!sample) continue;

        GstCaps *caps = gst_sample_get_caps(sample);
        GstBuffer *buffer = gst_sample_get_buffer(sample);
        if (caps && buffer) {
            GstStructure *s = gst_caps_get_structure(caps, 0);
            int w = 0, h = 0;
            gst_structure_get_int(s, "width", &w);
            gst_structure_get_int(s, "height", &h);

            const char *fmt = gst_structure_get_string(s, "format");
            GstMapInfo map;
            if (w > 0 && h > 0 && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
                cv::Mat copy;
                if (fmt && (std::strcmp(fmt, "BGRx") == 0 || std::strcmp(fmt, "BGRA") == 0)) {
                    size_t min_step = static_cast<size_t>(w) * 4;
                    size_t step = (map.size >= static_cast<size_t>(h) * min_step)
                                      ? (map.size / static_cast<size_t>(h))
                                      : min_step;
                    cv::Mat wrapped(h, w, CV_8UC4, map.data, step);
                    cv::cvtColor(wrapped, copy, cv::COLOR_BGRA2BGR);
                } else {
                    size_t min_step = static_cast<size_t>(w) * 3;
                    size_t step = (map.size >= static_cast<size_t>(h) * min_step)
                                      ? (map.size / static_cast<size_t>(h))
                                      : min_step;
                    cv::Mat wrapped(h, w, CV_8UC3, map.data, step);
                    copy = wrapped.clone();
                }
                gst_buffer_unmap(buffer, &map);

                pthread_mutex_lock(&g_frame_mtx);
                g_raw_frame = std::move(copy);
                g_raw_seq++;
                pthread_mutex_unlock(&g_frame_mtx);
            }
        }
        gst_sample_unref(sample);
    }

    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(sink);
    gst_object_unref(pipeline);
    std::printf("[camera_thread] Exited\n");
    return nullptr;
}

/* ============================ 執行緒 2: ai_vision_thread ============================ */

static void *ai_vision_thread_fn(void *) {
    cv::Mat prev_gray;
    uint64_t last_seq = 0;
    std::vector<int> jpg_params = {cv::IMWRITE_JPEG_QUALITY, g_jpeg_quality};
    const int64_t period_us = 1000000 / g_ai_max_fps;

    VisionWorkerPool pool;
    bool pool_ok = vision_pool_start(pool);

    while (g_running.load()) {
        auto iter_start = std::chrono::steady_clock::now();

        cv::Mat frame;
        pthread_mutex_lock(&g_frame_mtx);
        if (!g_raw_frame.empty() && g_raw_seq != last_seq) {
            /* 零複製淺拷貝：camera_thread 永遠會替換成新的 Mat */
            frame = g_raw_frame;
            last_seq = g_raw_seq;
        }
        pthread_mutex_unlock(&g_frame_mtx);

        if (frame.empty()) {
            usleep(20000);
            continue;
        }

        std::string badge_color;
        bool is_dark = false;
        pthread_mutex_lock(&g_state_mtx);
        badge_color = g_state.badge_color;
        is_dark = g_state.is_dark;
        pthread_mutex_unlock(&g_state_mtx);

        /* 縮小至 320x240 執行灰階模糊、動態偵測與 HSV 識別色分析（像素量減為 1/4） */
        cv::Mat small_bgr, curr_gray;
        cv::resize(frame, small_bgr, cv::Size(320, 240), 0, 0, cv::INTER_LINEAR);
        cv::cvtColor(small_bgr, curr_gray, cv::COLOR_BGR2GRAY);
        cv::GaussianBlur(curr_gray, curr_gray, cv::Size(3, 3), 0);

        const cv::Mat *prev_ptr =
            (!prev_gray.empty() && prev_gray.size() == curr_gray.size()) ? &prev_gray : nullptr;

        if (pool_ok) {
            vision_pool_dispatch(pool, &small_bgr, &curr_gray, prev_ptr, badge_color);
        }

        /* 同時主 AI 執行緒在 GPU 跑 TensorRT YOLOv8n-Pose */
        Person person;
        bool found = false;
        float infer_ms = 0.0f;
        if (g_trt_loaded) {
            float conf = is_dark ? 0.30f : 0.45f;
            found = g_detector.infer(frame, conf, person);
            infer_ms = g_detector.last_ms();
        }

        int total_motion_px = 0;
        int total_badge_px = 0;
        if (pool_ok) {
            vision_pool_wait(pool, total_motion_px, total_badge_px);
        }

        prev_gray = curr_gray;

        int total_px = small_bgr.rows * small_bgr.cols;
        bool motion = (total_motion_px > total_px * 0.015);
        bool badge_ok = (total_badge_px > total_px * 0.008);

        /* 更新共享 AI 狀態 */
        pthread_mutex_lock(&g_state_mtx);
        g_state.person_found = found;
        g_state.motion_detected = motion;
        g_state.badge_ok = badge_ok;
        g_state.infer_ms = infer_ms;
        pthread_mutex_unlock(&g_state_mtx);

        /* 僅在有瀏覽器觀看 /stream 或近期拉取 /frame.jpg 時才繪製 HUD 並壓縮 JPEG，大幅節省 TX2 CPU 與發熱 */
        if (has_active_viewer()) {
            int out_w = std::min(g_stream_width, frame.cols);
            int out_h = (out_w == frame.cols)
                            ? frame.rows
                            : static_cast<int>(std::lround(static_cast<double>(frame.rows) * out_w / frame.cols));
            out_w &= ~1;
            out_h &= ~1;
            if (out_w < 2) out_w = 2;
            if (out_h < 2) out_h = 2;

            cv::Mat disp;
            if (out_w == frame.cols && out_h == frame.rows) {
                disp = frame.clone();
            } else {
                cv::resize(frame, disp, cv::Size(out_w, out_h), 0, 0, cv::INTER_LINEAR);
            }

            if (found) {
                float sx = static_cast<float>(disp.cols) / static_cast<float>(frame.cols);
                float sy = static_cast<float>(disp.rows) / static_cast<float>(frame.rows);
                draw_skeleton_simple(disp, person, 0.30f, sx, sy);
            }

            char hud[128];
            std::snprintf(hud, sizeof(hud), "YOLO:%s | MOTION:%s | BADGE(%s):%s | %.1fms",
                          found ? "PERSON" : "NONE",
                          motion ? "YES" : "NO",
                          badge_color.c_str(),
                          badge_ok ? "VALID" : "NO",
                          infer_ms);
            cv::rectangle(disp, cv::Rect(0, 0, disp.cols, 26), cv::Scalar(15, 20, 30), -1);
            cv::putText(disp, hud, cv::Point(6, 18), cv::FONT_HERSHEY_SIMPLEX, 0.44,
                        badge_ok ? cv::Scalar(80, 255, 120) : cv::Scalar(0, 220, 255), 1, cv::LINE_AA);

            if (is_dark) {
                cv::rectangle(disp, cv::Rect(0, disp.rows - 24, disp.cols, 24),
                              cv::Scalar(0, 0, 150), -1);
                cv::putText(disp, "NIGHT GUARD ACTIVE (LOW LIGHT)",
                            cv::Point(8, disp.rows - 7), cv::FONT_HERSHEY_SIMPLEX, 0.46,
                            cv::Scalar(255, 255, 255), 1, cv::LINE_AA);
            }

            std::vector<uchar> encoded;
            if (cv::imencode(".jpg", disp, encoded, jpg_params)) {
                int64_t ts_ms = now_steady_ms();
                pthread_mutex_lock(&g_jpeg_mtx);
                g_jpeg_buf = std::move(encoded);
                g_jpeg_seq++;
                g_jpeg_ts_ms = ts_ms;
                pthread_mutex_unlock(&g_jpeg_mtx);
            }
        }

        auto iter_end = std::chrono::steady_clock::now();
        int64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(iter_end - iter_start).count();
        int64_t remain_us = period_us - elapsed_us;
        while (remain_us > 0 && g_running.load()) {
            int64_t chunk = (remain_us > 20000) ? 20000 : remain_us;
            usleep(static_cast<useconds_t>(chunk));
            remain_us -= chunk;
        }
    }

    vision_pool_stop(pool);
    std::printf("[ai_vision_thread] Exited\n");
    return nullptr;
}

/* ============================ 執行緒 3: sensor_hw_thread ============================ */

static void *sensor_hw_thread_fn(void *) {
    uint32_t last_solid = 0xFFFFFFFFu;
    uint32_t last_blink = 0xFFFFFFFFu;
    bool prev_alarm = false;

    while (g_running.load()) {
        int adc = drv_read_adc();
        bool is_dark = g_dark_below ? (adc <= g_dark_thresh) : (adc >= g_dark_thresh);

        uint32_t solid = 0;
        uint32_t blink = 0;
        bool trigger_alarm_log = false;

        pthread_mutex_lock(&g_state_mtx);
        g_state.adc = adc;
        g_state.is_dark = is_dark;

        /* 離家警戒模式或夜間昏暗時，偵測到無識別證闖入則觸發警報 */
        if ((g_state.mode == "AWAY") && (g_state.person_found || g_state.motion_detected) && !g_state.badge_ok) {
            if (!g_state.alarm) {
                g_state.alarm = true;
                trigger_alarm_log = true;
            }
        }

        /* 計算 4 顆 LED 燈號：
         * LED1(bit0)=綠(系統正常), LED2(bit1)=黃(等待授權/情境燈),
         * LED3(bit2)=藍(驗證通過/解鎖), LED4(bit3)=紅(異常警告) */
        if (g_state.alarm) {
            solid = (1u << 0);
            blink = (1u << 3); /* 紅燈閃爍警告 */
        } else if (g_state.pending_auth && !g_state.remote_authorized) {
            solid = (1u << 0);
            blink = (1u << 1); /* 黃燈閃爍等待手機授權 */
        } else if (g_state.vault_unlocked) {
            solid = (1u << 0) | (1u << 2); /* 綠 + 藍恆亮 */
            if (is_dark) solid |= (1u << 1); /* 夜間補光 */
        } else if (g_state.mode == "THEATER") {
            solid = (1u << 2); /* 劇院氣氛藍燈 */
        } else if (g_state.mode == "AWAY") {
            solid = (1u << 0);
            blink = (1u << 2); /* 警戒巡邏閃爍 */
        } else {
            /* 回家模式：依 MCP3008 日夜自動調光 */
            solid = (1u << 0);
            if (is_dark) {
                solid |= (1u << 1) | (1u << 2); /* 天暗自動開啟情境照明燈 */
            }
        }

        g_state.led_solid = solid;
        g_state.led_blink = blink;
        pthread_mutex_unlock(&g_state_mtx);

        if (solid != last_solid || blink != last_blink) {
            drv_set_leds(solid, blink);
            last_solid = solid;
            last_blink = blink;
        }

        if (trigger_alarm_log && !prev_alarm) {
            drv_log_event("ALARM", "Intrusion detected in AWAY mode");
        }
        prev_alarm = trigger_alarm_log;

        usleep(250000); /* 250 ms */
    }

    drv_set_leds(0, 0);
    std::printf("[sensor_hw_thread] Exited\n");
    return nullptr;
}

/* ============================ 執行緒 4: auth_poll_thread ============================ */

static void *auth_poll_thread_fn(void *) {
    while (g_running.load()) {
        bool ready_to_ioctl = false;
        std::string pwd;
        bool ai_ok = false;

        /* 輪詢雙人協同狀態：必須同時滿足「中控台已輸密碼」且「手機端已按 Authorize」 */
        pthread_mutex_lock(&g_state_mtx);
        if (g_state.pending_auth && g_state.remote_authorized) {
            ready_to_ioctl = true;
            pwd = g_state.pending_pwd;
            /* 第五幕：確認 AI 偵測到合法識別色 (或未載入鏡頭時放行) */
            ai_ok = g_state.badge_ok;
            g_state.pending_auth = false;
            g_state.remote_authorized = false;
            g_state.pending_pwd.clear();
        }
        pthread_mutex_unlock(&g_state_mtx);

        if (ready_to_ioctl) {
            struct smarthome_unlock_req req;
            std::memset(&req, 0, sizeof(req));
            std::snprintf(req.password, sizeof(req.password), "%s", pwd.c_str());
            req.remote_auth = 1;
            req.ai_verified = ai_ok ? 1 : 0;

            pthread_mutex_lock(&g_drv_mtx);
            if (g_drv_fd >= 0) {
                ioctl(g_drv_fd, SMARTHOME_IOC_UNLOCK, &req);
            } else {
                req.result = (pwd == "2026" && ai_ok) ? 1 : 0;
                std::snprintf(req.reason, sizeof(req.reason), "%s",
                              req.result ? "SUCCESS (No Driver)" : "DENIED (No Driver)");
            }
            pthread_mutex_unlock(&g_drv_mtx);

            pthread_mutex_lock(&g_state_mtx);
            if (req.result == 1) {
                g_state.vault_unlocked = true;
                g_state.alarm = false;
                g_state.last_unlock_msg = "✅ 驗證通過！保險室已解鎖 (" + std::string(req.reason) + ")";
            } else {
                g_state.vault_unlocked = false;
                g_state.alarm = true;
                g_state.last_unlock_msg = "❌ 解鎖拒絕：" + std::string(req.reason);
            }
            pthread_mutex_unlock(&g_state_mtx);

            std::printf("[auth_poll_thread] ioctl UNLOCK -> result=%d (%s)\n",
                        req.result, req.reason);
        }

        usleep(200000); /* 每 200 ms 輪詢一次 */
    }

    std::printf("[auth_poll_thread] Exited\n");
    return nullptr;
}

/* ============================ 執行緒 5: 內建 HTTP + MJPEG 伺服器 ============================ */

static void set_socket_timeouts(int fd, int recv_sec, int send_sec) {
    struct timeval rtv;
    rtv.tv_sec = recv_sec;
    rtv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));

    struct timeval stv;
    stv.tv_sec = send_sec;
    stv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
}

static bool send_all(int fd, const void *data, size_t len) {
    const char *p = static_cast<const char *>(data);
    int eintr_retries = 0;
    while (len > 0 && g_running.load()) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n > 0) {
            p += n;
            len -= static_cast<size_t>(n);
            eintr_retries = 0;
        } else if (n < 0 && errno == EINTR && eintr_retries < 5) {
            ++eintr_retries;
        } else {
            return false;
        }
    }
    return len == 0;
}

static void send_http_binary(int fd, const char *status, const char *ctype,
                             const void *data, size_t len, const char *extra_headers) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << "\r\n"
        << "Content-Type: " << ctype << "\r\n"
        << "Content-Length: " << len << "\r\n"
        << "Cache-Control: no-store, no-cache, must-revalidate, max-age=0\r\n"
        << "Pragma: no-cache\r\n";
    if (extra_headers && *extra_headers) {
        oss << extra_headers;
    }
    oss << "Connection: close\r\n\r\n";
    std::string hdr = oss.str();
    if (send_all(fd, hdr.data(), hdr.size()) && len > 0) {
        send_all(fd, data, len);
    }
}

static void send_http_response(int fd, const char *status, const char *ctype, const std::string &body) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << "\r\n"
        << "Content-Type: " << ctype << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-cache\r\n"
        << "Connection: close\r\n\r\n";
    std::string hdr = oss.str();
    send_all(fd, hdr.data(), hdr.size());
    send_all(fd, body.data(), body.size());
}

static std::string get_query_param(const std::string &path, const std::string &key) {
    size_t q = path.find('?');
    if (q == std::string::npos) return "";
    std::string qs = path.substr(q + 1);
    std::string k = key + "=";
    size_t pos = qs.find(k);
    if (pos == std::string::npos) return "";
    pos += k.size();
    size_t end = qs.find('&', pos);
    return (end == std::string::npos) ? qs.substr(pos) : qs.substr(pos, end - pos);
}

static std::string json_escape(const std::string &s) {
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        if (c != '\n' && c != '\r') out.push_back(c);
    }
    return out;
}

struct StreamClientGuard {
    ~StreamClientGuard() {
        g_stream_clients.fetch_sub(1);
    }
};

struct HttpWorkerGuard {
    ~HttpWorkerGuard() {
        g_http_workers.fetch_sub(1);
    }
};

static void *mjpeg_client_fn(void *arg) {
    StreamClientGuard guard;
    int cfd = *static_cast<int *>(arg);
    delete static_cast<int *>(arg);

    set_socket_timeouts(cfd, 3, 3);
    int nodelay = 1;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    int sndbuf = 32768;
    setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
        "Cache-Control: no-store, no-cache, must-revalidate\r\n"
        "Pragma: no-cache\r\n"
        "Connection: close\r\n\r\n";
    if (!send_all(cfd, hdr, std::strlen(hdr))) {
        close(cfd);
        return nullptr;
    }

    const int64_t stream_period_us = 1000000 / g_stream_max_fps;
    uint64_t last_seq = 0;
    while (g_running.load()) {
        std::vector<uchar> jpg;
        pthread_mutex_lock(&g_jpeg_mtx);
        if (!g_jpeg_buf.empty() && g_jpeg_seq != last_seq) {
            jpg = g_jpeg_buf;
            last_seq = g_jpeg_seq;
        }
        pthread_mutex_unlock(&g_jpeg_mtx);

        if (jpg.empty()) {
            usleep(20000);
            continue;
        }

        auto send_start = std::chrono::steady_clock::now();
        char part[128];
        int plen = std::snprintf(part, sizeof(part),
                                 "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n",
                                 jpg.size());
        if (plen <= 0 ||
            !send_all(cfd, part, static_cast<size_t>(plen)) ||
            !send_all(cfd, jpg.data(), jpg.size()) ||
            !send_all(cfd, "\r\n", 2)) {
            break;
        }

        auto send_end = std::chrono::steady_clock::now();
        int64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(send_end - send_start).count();
        int64_t remain_us = stream_period_us - elapsed_us;
        while (remain_us > 0 && g_running.load()) {
            int64_t chunk = (remain_us > 20000) ? 20000 : remain_us;
            usleep(static_cast<useconds_t>(chunk));
            remain_us -= chunk;
        }
    }

    close(cfd);
    return nullptr;
}

static void handle_http_client(int cfd) {
    set_socket_timeouts(cfd, 2, 2);

    char req[2048] = {0};
    ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
    if (n <= 0) {
        close(cfd);
        return;
    }

    std::istringstream iss(req);
    std::string method, path;
    iss >> method >> path;

    if (path == "/stream") {
        if (g_stream_clients.fetch_add(1) >= kMaxStreamClients) {
            g_stream_clients.fetch_sub(1);
            send_http_response(cfd, "503 Service Unavailable", "text/plain", "Too many stream clients");
            close(cfd);
            return;
        }
        pthread_t th;
        int *pfd = new int(cfd);
        if (pthread_create(&th, nullptr, mjpeg_client_fn, pfd) == 0) {
            pthread_detach(th);
        } else {
            delete pfd;
            g_stream_clients.fetch_sub(1);
            close(cfd);
        }
        return;
    }

    if (path == "/frame.jpg" || path.rfind("/frame.jpg?", 0) == 0) {
        int64_t req_ms = now_steady_ms();
        g_last_frame_req_ms.store(req_ms);
        int nodelay = 1;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        std::vector<uchar> jpg;
        uint64_t seq = 0;
        int64_t ts_ms = 0;
        const int kMaxWaitIters = 30;
        for (int i = 0; i <= kMaxWaitIters && g_running.load(); ++i) {
            int64_t cur_ms = now_steady_ms();
            pthread_mutex_lock(&g_jpeg_mtx);
            bool has_buf = !g_jpeg_buf.empty();
            bool is_fresh = has_buf && (g_jpeg_ts_ms > 0) && ((cur_ms - g_jpeg_ts_ms) <= 1500);
            if (is_fresh || (has_buf && i == kMaxWaitIters)) {
                jpg = g_jpeg_buf;
                seq = g_jpeg_seq;
                ts_ms = g_jpeg_ts_ms;
            }
            pthread_mutex_unlock(&g_jpeg_mtx);

            if (!jpg.empty()) break;
            if (i < kMaxWaitIters) usleep(20000);
        }

        if (jpg.empty()) {
            send_http_response(cfd, "503 Service Unavailable", "text/plain", "Camera warming up");
        } else {
            int64_t age_ms = (ts_ms > 0) ? (now_steady_ms() - ts_ms) : 0;
            if (age_ms < 0) age_ms = 0;
            char extra[128];
            std::snprintf(extra, sizeof(extra),
                          "X-Frame-Seq: %llu\r\nX-Frame-Age-Ms: %lld\r\n",
                          static_cast<unsigned long long>(seq),
                          static_cast<long long>(age_ms));
            send_http_binary(cfd, "200 OK", "image/jpeg", jpg.data(), jpg.size(), extra);
        }
        close(cfd);
        return;
    }

    if (path == "/" || path.rfind("/?", 0) == 0) {
        send_http_response(cfd, "200 OK", "text/html; charset=utf-8", kDashboardHtml);
    } else if (path == "/mobile" || path.rfind("/mobile?", 0) == 0) {
        send_http_response(cfd, "200 OK", "text/html; charset=utf-8", kMobileHtml);
    } else if (path == "/api/status") {
        SmartHomeState s;
        pthread_mutex_lock(&g_state_mtx);
        s = g_state;
        pthread_mutex_unlock(&g_state_mtx);

        std::ostringstream js;
        js << "{"
           << "\"mode\":\"" << s.mode << "\","
           << "\"mode_label\":\"" << mode_to_label(s.mode) << "\","
           << "\"vault_unlocked\":" << (s.vault_unlocked ? "true" : "false") << ","
           << "\"alarm\":" << (s.alarm ? "true" : "false") << ","
           << "\"pending_auth\":" << (s.pending_auth ? "true" : "false") << ","
           << "\"remote_authorized\":" << (s.remote_authorized ? "true" : "false") << ","
           << "\"adc\":" << s.adc << ","
           << "\"is_dark\":" << (s.is_dark ? "true" : "false") << ","
           << "\"led_solid\":" << s.led_solid << ","
           << "\"led_blink\":" << s.led_blink << ","
           << "\"person_found\":" << (s.person_found ? 1 : 0) << ","
           << "\"motion\":" << (s.motion_detected ? "true" : "false") << ","
           << "\"badge_ok\":" << (s.badge_ok ? "true" : "false") << ","
           << "\"infer_ms\":" << s.infer_ms << ","
           << "\"stream_fps\":" << g_stream_max_fps << ","
           << "\"last_unlock_msg\":\"" << json_escape(s.last_unlock_msg) << "\""
           << "}";
        send_http_response(cfd, "200 OK", "application/json; charset=utf-8", js.str());
    } else if (path.rfind("/api/mode", 0) == 0) {
        std::string name = get_query_param(path, "name");
        pthread_mutex_lock(&g_state_mtx);
        if (name == "RESET") {
            g_state.alarm = false;
            g_state.vault_unlocked = false;
            g_state.pending_auth = false;
            g_state.remote_authorized = false;
            g_state.mode = "HOME";
            g_state.last_unlock_msg = "已解除警報並重新上鎖保險室";
        } else if (name == "HOME" || name == "THEATER" || name == "AWAY") {
            g_state.mode = name;
            if (name == "AWAY") g_state.vault_unlocked = false;
        }
        pthread_mutex_unlock(&g_state_mtx);
        drv_log_event("MODE", name.c_str());
        send_http_response(cfd, "200 OK", "text/plain", "OK");
    } else if (path.rfind("/api/badge", 0) == 0) {
        std::string color = get_query_param(path, "color");
        if (color == "blue" || color == "red" || color == "green") {
            pthread_mutex_lock(&g_state_mtx);
            g_state.badge_color = color;
            pthread_mutex_unlock(&g_state_mtx);
        }
        send_http_response(cfd, "200 OK", "text/plain", "OK");
    } else if (path.rfind("/api/unlock_request", 0) == 0) {
        std::string pwd = get_query_param(path, "pwd");
        pthread_mutex_lock(&g_state_mtx);
        g_state.pending_pwd = pwd;
        g_state.pending_auth = true;
        g_state.remote_authorized = false;
        g_state.alarm = false;
        g_state.last_unlock_msg = "⏳ 已送出密碼，等待手機端按下 Authorize 授權...";
        pthread_mutex_unlock(&g_state_mtx);
        drv_log_event("REQUEST", "Password entered; waiting mobile Authorize");
        send_http_response(cfd, "200 OK", "text/plain", "PENDING");
    } else if (path.rfind("/api/authorize", 0) == 0) {
        std::string allow = get_query_param(path, "allow");
        pthread_mutex_lock(&g_state_mtx);
        if (allow == "1") {
            if (g_state.pending_auth) {
                g_state.remote_authorized = true;
                g_state.last_unlock_msg = "📱 手機已按下 Authorize，中控台輪詢驗證中...";
            }
        } else {
            g_state.pending_auth = false;
            g_state.remote_authorized = false;
            g_state.pending_pwd.clear();
            g_state.last_unlock_msg = "❌ 手機端已拒絕此次解鎖請求";
        }
        pthread_mutex_unlock(&g_state_mtx);
        if (allow != "1") drv_log_event("MOBILE", "Remote Authorize DENIED");
        send_http_response(cfd, "200 OK", "text/plain", "OK");
    } else if (path == "/api/logs") {
        std::string logs = drv_read_blackbox();
        send_http_response(cfd, "200 OK", "text/plain; charset=utf-8", logs);
    } else if (path == "/api/clear_logs") {
        pthread_mutex_lock(&g_drv_mtx);
        if (g_drv_fd >= 0) ioctl(g_drv_fd, SMARTHOME_IOC_CLEAR_LOG);
        pthread_mutex_unlock(&g_drv_mtx);
        send_http_response(cfd, "200 OK", "text/plain", "CLEARED");
    } else {
        send_http_response(cfd, "404 Not Found", "text/plain", "Not Found");
    }

    close(cfd);
}

static void *http_worker_fn(void *arg) {
    HttpWorkerGuard guard;
    int cfd = *static_cast<int *>(arg);
    delete static_cast<int *>(arg);
    handle_http_client(cfd);
    return nullptr;
}

/* ============================ 主程式入口 ============================ */

int main(int argc, char **argv) {
    std::string engine_path = "yolov8n-pose.engine";
    bool use_usb = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--usb") == 0) {
            use_usb = true;
        } else if (std::strcmp(argv[i], "--dark-below") == 0) {
            g_dark_below = true;
        } else if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            g_http_port = std::atoi(argv[++i]);
        } else {
            engine_path = argv[i];
        }
    }

    g_dark_thresh = get_env_int("DARK_THRESH", 512);
    if (get_env_int("DARK_BELOW", 0) != 0) g_dark_below = true;
    g_ai_max_fps = clamp_int(get_env_int("AI_MAX_FPS", 6), 1, 30);
    g_stream_max_fps = clamp_int(get_env_int("STREAM_MAX_FPS", 5), 1, 30);
    g_jpeg_quality = clamp_int(get_env_int("JPEG_QUALITY", 55), 20, 95);
    g_stream_width = clamp_int(get_env_int("STREAM_WIDTH", 480), 160, 640);

    const char *env_pipe = std::getenv("SH_PIPELINE");
    if (env_pipe && *env_pipe) {
        g_pipeline_str = env_pipe;
    } else if (use_usb) {
        g_pipeline_str =
            "v4l2src device=/dev/video0 ! "
            "video/x-raw, width=640, height=480 ! "
            "videoconvert ! video/x-raw, format=BGR ! "
            "appsink name=frames max-buffers=1 drop=true sync=false";
    } else {
        g_pipeline_str =
            "nvarguscamerasrc ! "
            "video/x-raw(memory:NVMM), width=640, height=480, format=NV12, framerate=15/1 ! "
            "nvvidconv ! video/x-raw, format=BGRx ! "
            "appsink name=frames max-buffers=1 drop=true sync=false";
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);

    gst_init(&argc, &argv);
    /* 避免 OpenCV 內部執行緒池與雙資料平行 worker 搶 TX2 核心 */
    cv::setNumThreads(1);

    /* 1. 開啟 /dev/smarthome 核心驅動 */
    g_drv_fd = open("/dev/smarthome", O_RDWR);
    if (g_drv_fd < 0) {
        std::fprintf(stderr, "[main] Warning: Cannot open /dev/smarthome (%s). Load smarthome_drv.ko first!\n",
                     std::strerror(errno));
    } else {
        std::printf("[main] Connected to /dev/smarthome kernel driver\n");
    }

    /* 2. 載入 TensorRT YOLOv8n-Pose 模型 */
    g_trt_loaded = g_detector.load(engine_path);
    if (!g_trt_loaded) {
        std::fprintf(stderr, "[main] Warning: Engine '%s' not loaded; running OpenCV Motion+Color only.\n",
                     engine_path.c_str());
    }

    /* 3. 啟動背景多執行緒 (任務平行) */
    pthread_t th_cam, th_ai, th_hw, th_poll;
    pthread_create(&th_cam, nullptr, camera_thread_fn, nullptr);
    pthread_create(&th_ai, nullptr, ai_vision_thread_fn, nullptr);
    pthread_create(&th_hw, nullptr, sensor_hw_thread_fn, nullptr);
    pthread_create(&th_poll, nullptr, auth_poll_thread_fn, nullptr);

    /* 4. 啟動 HTTP 中控與手機授權伺服器 */
    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(static_cast<uint16_t>(g_http_port));

    if (bind(sfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0 ||
        listen(sfd, 16) < 0) {
        std::fprintf(stderr, "[main] Failed to listen on port %d: %s\n",
                     g_http_port, std::strerror(errno));
        g_running.store(0);
    } else {
        std::printf("\n============================================================\n");
        std::printf("  阿爾法智慧宅「夜幕守護計畫」已啟動！\n");
        std::printf("  TX2 中控台 GUI : http://localhost:%d/\n", g_http_port);
        std::printf("  手機遠端授權頁 : http://<TX2_IP>:%d/mobile\n", g_http_port);
        std::printf("  預設保險室密碼 : 2026  (按 Ctrl+C 安全結束)\n");
        std::printf("  串流與效能上限 : AI=%dFPS, Stream=%dFPS, JPEG=%d, Width=%d\n",
                    g_ai_max_fps, g_stream_max_fps, g_jpeg_quality, g_stream_width);
        std::printf("============================================================\n\n");
    }

    while (g_running.load()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sfd, &rfds);
        struct timeval tv = {0, 200000}; /* 200 ms timeout */
        int ret = select(sfd + 1, &rfds, nullptr, nullptr, &tv);
        if (ret > 0 && FD_ISSET(sfd, &rfds)) {
            int cfd = accept(sfd, nullptr, nullptr);
            if (cfd >= 0) {
                if (g_http_workers.fetch_add(1) >= kMaxHttpWorkers) {
                    g_http_workers.fetch_sub(1);
                    set_socket_timeouts(cfd, 1, 1);
                    send_http_response(cfd, "503 Service Unavailable", "text/plain", "Server Busy");
                    close(cfd);
                } else {
                    pthread_t th;
                    int *pfd = new int(cfd);
                    if (pthread_create(&th, nullptr, http_worker_fn, pfd) == 0) {
                        pthread_detach(th);
                    } else {
                        delete pfd;
                        g_http_workers.fetch_sub(1);
                        close(cfd);
                    }
                }
            }
        }
    }

    close(sfd);
    pthread_join(th_cam, nullptr);
    pthread_join(th_ai, nullptr);
    pthread_join(th_hw, nullptr);
    pthread_join(th_poll, nullptr);

    if (g_drv_fd >= 0) close(g_drv_fd);
    std::printf("[main] All threads joined cleanly. Goodbye!\n");
    return 0;
}
