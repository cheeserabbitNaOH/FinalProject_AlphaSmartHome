#include "yolo_pose_trt.hpp"

#include <NvInfer.h>
#include <cuda_runtime_api.h>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <vector>

namespace {

class TrtLogger : public nvinfer1::ILogger {
public:
    void log(Severity severity, const char *msg) noexcept override {
        if (severity <= Severity::kWARNING) {
            std::fprintf(stderr, "[TRT] %s\n", msg);
        }
    }
};

TrtLogger gLogger;

} // namespace

struct YoloPoseTRT::Impl {
    nvinfer1::IRuntime *runtime = nullptr;
    nvinfer1::ICudaEngine *engine = nullptr;
    nvinfer1::IExecutionContext *ctx = nullptr;
    cudaStream_t stream = nullptr;
    void *dev[2] = {nullptr, nullptr};
    int in_idx = 0;
    int out_idx = 1;
    int in_w = 320;
    int in_h = 320;
    int out_c = 56;
    int out_n = 2100;
    size_t in_bytes = 0;
    size_t out_bytes = 0;
    float last_infer_ms = 0.0f;
    float *host_in = nullptr;
    float *host_out = nullptr;
    bool pinned_in = false;
    bool pinned_out = false;
    std::vector<float> host_in_vec;
    std::vector<float> host_out_vec;
    cv::Mat canvas;
    int last_src_w = 0;
    int last_src_h = 0;

    void release() {
        if (stream) {
            cudaStreamDestroy(stream);
            stream = nullptr;
        }
        for (int i = 0; i < 2; ++i) {
            if (dev[i]) {
                cudaFree(dev[i]);
                dev[i] = nullptr;
            }
        }
        if (host_in) {
            if (pinned_in) {
                cudaFreeHost(host_in);
            }
            host_in = nullptr;
            pinned_in = false;
        }
        if (host_out) {
            if (pinned_out) {
                cudaFreeHost(host_out);
            }
            host_out = nullptr;
            pinned_out = false;
        }
        host_in_vec.clear();
        host_out_vec.clear();
        canvas.release();
        last_src_w = 0;
        last_src_h = 0;
        if (ctx) {
            ctx->destroy();
            ctx = nullptr;
        }
        if (engine) {
            engine->destroy();
            engine = nullptr;
        }
        if (runtime) {
            runtime->destroy();
            runtime = nullptr;
        }
    }

    ~Impl() {
        release();
    }
};

YoloPoseTRT::YoloPoseTRT() : p_(new Impl()) {}

YoloPoseTRT::~YoloPoseTRT() = default;

bool YoloPoseTRT::load(const std::string &engine_path) {
    p_->release();

    std::ifstream file(engine_path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        std::fprintf(stderr, "[YoloPoseTRT] Failed to open engine file: %s\n",
                     engine_path.c_str());
        return false;
    }

    std::streamsize size = file.tellg();
    if (size <= 0) {
        std::fprintf(stderr, "[YoloPoseTRT] Engine file is empty: %s\n",
                     engine_path.c_str());
        return false;
    }

    file.seekg(0, std::ios::beg);
    std::vector<char> blob(static_cast<size_t>(size));
    if (!file.read(blob.data(), size)) {
        std::fprintf(stderr, "[YoloPoseTRT] Failed to read engine file: %s\n",
                     engine_path.c_str());
        return false;
    }

    p_->runtime = nvinfer1::createInferRuntime(gLogger);
    if (!p_->runtime) {
        std::fprintf(stderr, "[YoloPoseTRT] createInferRuntime failed\n");
        return false;
    }

    p_->engine = p_->runtime->deserializeCudaEngine(blob.data(), blob.size());
    if (!p_->engine) {
        std::fprintf(stderr, "[YoloPoseTRT] deserializeCudaEngine failed\n");
        p_->release();
        return false;
    }

    p_->ctx = p_->engine->createExecutionContext();
    if (!p_->ctx) {
        std::fprintf(stderr, "[YoloPoseTRT] createExecutionContext failed\n");
        p_->release();
        return false;
    }

    p_->in_idx = p_->engine->getBindingIndex("images");
    p_->out_idx = p_->engine->getBindingIndex("output0");
    if (p_->in_idx < 0 || p_->out_idx < 0) {
        /* Fallback: find input and output bindings by direction */
        int nb = p_->engine->getNbBindings();
        for (int i = 0; i < nb; ++i) {
            if (p_->engine->bindingIsInput(i)) {
                p_->in_idx = i;
            } else {
                p_->out_idx = i;
            }
        }
    }

    if (p_->in_idx < 0 || p_->out_idx < 0 || p_->in_idx > 1 || p_->out_idx > 1) {
        std::fprintf(stderr, "[YoloPoseTRT] Unexpected binding indices: in=%d out=%d\n",
                     p_->in_idx, p_->out_idx);
        p_->release();
        return false;
    }

    nvinfer1::Dims in_dims = p_->engine->getBindingDimensions(p_->in_idx);
    nvinfer1::Dims out_dims = p_->engine->getBindingDimensions(p_->out_idx);

    if (in_dims.nbDims == 4) {
        p_->in_h = in_dims.d[2];
        p_->in_w = in_dims.d[3];
    }
    if (out_dims.nbDims == 3) {
        p_->out_c = out_dims.d[1];
        p_->out_n = out_dims.d[2];
    }

    const size_t in_elems = static_cast<size_t>(3) * static_cast<size_t>(p_->in_w) * static_cast<size_t>(p_->in_h);
    const size_t out_elems = static_cast<size_t>(p_->out_c) * static_cast<size_t>(p_->out_n);
    p_->in_bytes = sizeof(float) * in_elems;
    p_->out_bytes = sizeof(float) * out_elems;

    if (cudaMallocHost(reinterpret_cast<void **>(&p_->host_in), p_->in_bytes) == cudaSuccess) {
        p_->pinned_in = true;
    } else {
        p_->host_in_vec.resize(in_elems);
        p_->host_in = p_->host_in_vec.data();
        p_->pinned_in = false;
    }

    if (cudaMallocHost(reinterpret_cast<void **>(&p_->host_out), p_->out_bytes) == cudaSuccess) {
        p_->pinned_out = true;
    } else {
        p_->host_out_vec.resize(out_elems);
        p_->host_out = p_->host_out_vec.data();
        p_->pinned_out = false;
    }

    p_->canvas.create(p_->in_h, p_->in_w, CV_8UC3);
    p_->canvas.setTo(cv::Scalar(114, 114, 114));
    p_->last_src_w = 0;
    p_->last_src_h = 0;

    if (cudaStreamCreate(&p_->stream) != cudaSuccess ||
        cudaMalloc(&p_->dev[p_->in_idx], p_->in_bytes) != cudaSuccess ||
        cudaMalloc(&p_->dev[p_->out_idx], p_->out_bytes) != cudaSuccess) {
        std::fprintf(stderr, "[YoloPoseTRT] CUDA resource allocation failed\n");
        p_->release();
        return false;
    }

    std::printf("[YoloPoseTRT] Loaded %s (in: 1x3x%dx%d, out: 1x%dx%d, pinned=%d/%d)\n",
                engine_path.c_str(), p_->in_h, p_->in_w, p_->out_c, p_->out_n,
                p_->pinned_in ? 1 : 0, p_->pinned_out ? 1 : 0);
    return true;
}

bool YoloPoseTRT::infer(const cv::Mat &bgr, float conf_thresh, Person &out) {
    if (!p_->ctx || bgr.empty()) {
        return false;
    }

    auto t0 = std::chrono::steady_clock::now();

    /* Step 1: Letterbox preprocessing (keep aspect ratio, gray padding 114) */
    float r = std::min(static_cast<float>(p_->in_w) / bgr.cols,
                       static_cast<float>(p_->in_h) / bgr.rows);
    int nw = static_cast<int>(std::round(bgr.cols * r));
    int nh = static_cast<int>(std::round(bgr.rows * r));
    int px = (p_->in_w - nw) / 2;
    int py = (p_->in_h - nh) / 2;

    if (bgr.cols != p_->last_src_w || bgr.rows != p_->last_src_h) {
        p_->canvas.setTo(cv::Scalar(114, 114, 114));
        p_->last_src_w = bgr.cols;
        p_->last_src_h = bgr.rows;
    }

    cv::resize(bgr, p_->canvas(cv::Rect(px, py, nw, nh)), cv::Size(nw, nh), 0, 0, cv::INTER_LINEAR);

    /* BGR -> RGB, /255.0, HWC -> NCHW float32 directly into host_in */
    const int hw = p_->in_h * p_->in_w;
    float *ch_r = p_->host_in;
    float *ch_g = p_->host_in + hw;
    float *ch_b = p_->host_in + hw * 2;
    const float inv255 = 1.0f / 255.0f;
    for (int y = 0; y < p_->in_h; ++y) {
        const cv::Vec3b *row = p_->canvas.ptr<cv::Vec3b>(y);
        int row_off = y * p_->in_w;
        for (int x = 0; x < p_->in_w; ++x) {
            const cv::Vec3b &px_bgr = row[x];
            int idx = row_off + x;
            ch_r[idx] = static_cast<float>(px_bgr[2]) * inv255;
            ch_g[idx] = static_cast<float>(px_bgr[1]) * inv255;
            ch_b[idx] = static_cast<float>(px_bgr[0]) * inv255;
        }
    }

    /* Step 2: H2D -> enqueueV2 -> D2H -> synchronize */
    cudaMemcpyAsync(p_->dev[p_->in_idx], p_->host_in, p_->in_bytes,
                    cudaMemcpyHostToDevice, p_->stream);
    p_->ctx->enqueueV2(p_->dev, p_->stream, nullptr);
    cudaMemcpyAsync(p_->host_out, p_->dev[p_->out_idx], p_->out_bytes,
                    cudaMemcpyDeviceToHost, p_->stream);
    cudaStreamSynchronize(p_->stream);

    auto t1 = std::chrono::steady_clock::now();
    p_->last_infer_ms = std::chrono::duration<float, std::milli>(t1 - t0).count();

    /* Step 3: Postprocessing (channel-first: o[c * N + i], top-1 person) */
    const float *o = p_->host_out;
    const int N = p_->out_n;

    int best = -1;
    float best_s = conf_thresh;
    for (int i = 0; i < N; ++i) {
        float sc = o[4 * N + i];
        if (sc > best_s) {
            best_s = sc;
            best = i;
        }
    }

    if (best < 0) {
        return false;
    }

    auto unx = [&](float x) { return (x - px) / r; };
    auto uny = [&](float y) { return (y - py) / r; };

    float cx = o[0 * N + best];
    float cy = o[1 * N + best];
    float bw = o[2 * N + best];
    float bh = o[3 * N + best];

    float x1 = std::max(0.0f, unx(cx - bw * 0.5f));
    float y1 = std::max(0.0f, uny(cy - bh * 0.5f));
    float x2 = std::min(static_cast<float>(bgr.cols - 1), unx(cx + bw * 0.5f));
    float y2 = std::min(static_cast<float>(bgr.rows - 1), uny(cy + bh * 0.5f));

    out.box = cv::Rect2f(x1, y1, std::max(0.0f, x2 - x1), std::max(0.0f, y2 - y1));
    out.score = best_s;

    for (int k = 0; k < NUM_KPT; ++k) {
        out.kp[k].x = unx(o[(5 + 3 * k + 0) * N + best]);
        out.kp[k].y = uny(o[(5 + 3 * k + 1) * N + best]);
        out.kp[k].conf = o[(5 + 3 * k + 2) * N + best];
    }

    return true;
}

float YoloPoseTRT::last_ms() const {
    return p_->last_infer_ms;
}
