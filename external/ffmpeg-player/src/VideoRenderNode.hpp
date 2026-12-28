#ifndef VIDEO_RENDER_NODE_HPP
#define VIDEO_RENDER_NODE_HPP

// ============================================================
// 视频渲染节点
//
// OpenGL 场景图（Qt5）下按优先级选择：
//   1. DRM_PRIME 帧 → EGLImage(dma-buf) → GL_TEXTURE_EXTERNAL_OES
//      零拷贝，YUV→RGB 由 GPU 采样器完成
//   2. DRM_PRIME 帧 → mmap → NV12 双平面纹理（零拷贝导入失败时回退）
//   3. 软解 YUV420P/NV12 → 平面纹理，着色器内做颜色转换
//   4. 其他像素格式 → sws 转 YUV420P 后走 3
// 纹理复用（glTexSubImage2D），不再每帧新建纹理。
//
// 非 OpenGL 场景图（software/RHI/Qt6）：CPU 转 RGBA，
// 并直接缩放到显示尺寸，减少转换量。
//
// 环境变量 FFPLAYER_ZEROCOPY=0 可禁用路径 1，FFPLAYER_GL=0 强制 CPU 路径。
// ============================================================

#include "DrmPrime.hpp"
#include "Logger.hpp"
#include "PlaybackLifecycle.hpp"
#include "RgaScaler.hpp"
#include "ShutdownTrace.hpp"

#include <QImage>
#include <QMatrix4x4>
#include <QQuickWindow>
#include <QSGNode>
#include <QSGSimpleTextureNode>
#include <QSGTexture>
#include <QtGlobal>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iomanip>
#include <locale>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include <chrono>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0) && !defined(QT_NO_OPENGL)
#define FFPLAYER_GL_RENDER 1
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGMaterial>
#include <QVector2D>
#include <dlfcn.h>
#if QT_VERSION >= QT_VERSION_CHECK(5, 8, 0)
#include <QSGRendererInterface>
#endif
#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES 0x8D65
#endif
#else
#define FFPLAYER_GL_RENDER 0
#endif

namespace ffmpeg_player {
namespace render {

inline bool EnvDisabled(const char *name) {
  const char *v = std::getenv(name);
  return v && std::strcmp(v, "0") == 0;
}

// The last frame unref can run MPP buffer-release callbacks. Scene-graph
// synchronization blocks the GUI, so retired frames must be freed elsewhere.
inline void RetireFrame(AVFrame *&frame) {
  if (!frame) return;
  auto *retired = frame;
  frame = nullptr;
  PlaybackCleanup::Instance().Enqueue([retired] {
    ShutdownTrace trace("frame-free", retired);
    auto *owned = retired;
    av_frame_free(&owned);
  });
}

inline bool IsFullRange(const AVFrame *f) {
  return f->color_range == AVCOL_RANGE_JPEG ||
         f->format == AV_PIX_FMT_YUVJ420P ||
         f->format == AV_PIX_FMT_YUVJ422P ||
         f->format == AV_PIX_FMT_YUVJ444P ||
         f->format == AV_PIX_FMT_YUVJ440P;
}

inline bool IsBt709(const AVFrame *f) {
  switch (f->colorspace) {
  case AVCOL_SPC_BT709:
    return true;
  case AVCOL_SPC_BT470BG:
  case AVCOL_SPC_SMPTE170M:
  case AVCOL_SPC_FCC:
    return false;
  default:
    return f->height >= 720;
  }
}

// rgb = M * (y, u, v, 1)，y/u/v 为 [0,1] 纹理采样值
inline QMatrix4x4 YuvToRgbMatrix(const AVFrame *f) {
  const bool full = IsFullRange(f);
  const bool bt709 = IsBt709(f);
  const float kr = bt709 ? 0.2126f : 0.299f;
  const float kb = bt709 ? 0.0722f : 0.114f;
  const float kg = 1.0f - kr - kb;
  const float ys = full ? 1.0f : 255.0f / 219.0f;
  const float cs = full ? 1.0f : 255.0f / 224.0f;
  const float yoff = full ? 0.0f : 16.0f / 255.0f;

  const float rv = 2.0f * (1.0f - kr) * cs;
  const float bu = 2.0f * (1.0f - kb) * cs;
  const float gu = 2.0f * (1.0f - kb) * kb / kg * cs;
  const float gv = 2.0f * (1.0f - kr) * kr / kg * cs;
  const float y0 = -ys * yoff;

  return QMatrix4x4(ys, 0.0f, rv, y0 - rv * 0.5f,           //
                    ys, -gu, -gv, y0 + (gu + gv) * 0.5f,    //
                    ys, bu, 0.0f, y0 - bu * 0.5f,           //
                    0.0f, 0.0f, 0.0f, 1.0f);
}

// ─── 旋转/摆放计算 ───────────────────────────────
struct Placement {
  QRectF tex_rect;
  QMatrix4x4 matrix;
};

inline Placement ComputePlacement(const QRectF &rect, int rotation) {
  Placement p;
  if (rotation == 0) {
    p.tex_rect = rect;
    return p;
  }
  const qreal cx = rect.x() + rect.width() / 2.0;
  const qreal cy = rect.y() + rect.height() / 2.0;
  const bool swap = (rotation == 90 || rotation == 270);
  p.tex_rect = swap ? QRectF(cx - rect.height() / 2.0, cy - rect.width() / 2.0,
                             rect.height(), rect.width())
                    : rect;
  p.matrix.translate(static_cast<float>(cx), static_cast<float>(cy), 0);
  p.matrix.rotate(static_cast<float>(rotation), 0, 0, 1);
  p.matrix.translate(static_cast<float>(-cx), static_cast<float>(-cy), 0);
  return p;
}

// ─── CPU 像素转换（sws） ─────────────────────────────
class SwsConverter {
public:
  ~SwsConverter() {
    ShutdownTrace trace("sws-free", this, sws_ != nullptr);
    if (sws_)
      sws_freeContext(sws_);
  }

  // 转换为 RGBA 并缩放到 dst_w x dst_h
  bool ToRgba(const AVFrame *frame, int dst_w, int dst_h, QImage &out) {
    if (out.width() != dst_w || out.height() != dst_h ||
        out.format() != QImage::Format_RGBA8888)
      out = QImage(dst_w, dst_h, QImage::Format_RGBA8888);
    if (out.isNull())
      return false;
    uint8_t *dst[4] = {out.bits(), nullptr, nullptr, nullptr};
    int dst_linesize[4] = {static_cast<int>(out.bytesPerLine()), 0, 0, 0};
    return Scale(frame, dst_w, dst_h, AV_PIX_FMT_RGBA, dst, dst_linesize);
  }

  // 转换为同尺寸 YUV420P（GL 路径处理不常见像素格式时使用）
  bool ToI420(const AVFrame *frame, AVFrame *out) {
    if (out->width != frame->width || out->height != frame->height ||
        out->format != AV_PIX_FMT_YUV420P || !out->data[0]) {
      av_frame_unref(out);
      out->width = frame->width;
      out->height = frame->height;
      out->format = AV_PIX_FMT_YUV420P;
      if (av_frame_get_buffer(out, 32) < 0)
        return false;
    }
    out->color_range = IsFullRange(frame) ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    out->colorspace = frame->colorspace;
    return Scale(frame, out->width, out->height, AV_PIX_FMT_YUV420P,
                 out->data, out->linesize);
  }

private:
  bool Scale(const AVFrame *frame, int dst_w, int dst_h, AVPixelFormat dst_fmt,
             uint8_t *const dst[], const int dst_linesize[]) {
    const uint8_t *src[4] = {nullptr, nullptr, nullptr, nullptr};
    int src_linesize[4] = {0, 0, 0, 0};
    AVPixelFormat src_fmt = static_cast<AVPixelFormat>(frame->format);

    std::unique_ptr<drm::Nv12Mapping> mapping;
    if (src_fmt == AV_PIX_FMT_DRM_PRIME) {
      drm::Nv12Layout layout;
      if (!drm::GetNv12Layout(frame, layout))
        return false;
      mapping = std::make_unique<drm::Nv12Mapping>(layout);
      if (!mapping->ok())
        return false;
      for (int i = 0; i < 2; ++i) {
        src[i] = mapping->data[i];
        src_linesize[i] = mapping->linesize[i];
      }
      src_fmt = AV_PIX_FMT_NV12;
    } else {
      for (int i = 0; i < 4; ++i) {
        src[i] = frame->data[i];
        src_linesize[i] = frame->linesize[i];
      }
    }

    const bool same_size = dst_w == frame->width && dst_h == frame->height;
    SwsContext *prev_sws = sws_;
    sws_ = sws_getCachedContext(sws_, frame->width, frame->height, src_fmt,
                                dst_w, dst_h, dst_fmt,
                                same_size ? SWS_POINT : SWS_FAST_BILINEAR,
                                nullptr, nullptr, nullptr);
    if (!sws_)
      return false;
    // swscale 默认按 BT.601 处理；仅在上下文/几何/格式/色彩参数变化时重设查找表。
    const bool bt709 = IsBt709(frame);
    const int full = IsFullRange(frame) ? 1 : 0;
    if (sws_ != prev_sws || !colorspace_set_ ||
        frame->width != last_src_w_ || frame->height != last_src_h_ ||
        src_fmt != last_src_fmt_ || dst_w != last_dst_w_ || dst_h != last_dst_h_ ||
        dst_fmt != last_dst_fmt_ || bt709 != last_bt709_ || full != last_full_) {
      const int *coefficients = sws_getCoefficients(bt709 ? SWS_CS_ITU709 : SWS_CS_ITU601);
      sws_setColorspaceDetails(sws_, coefficients, full, coefficients,
                               dst_fmt == AV_PIX_FMT_RGBA ? 1 : full, 0, 1 << 16, 1 << 16);
      colorspace_set_ = true;
      last_src_w_ = frame->width;
      last_src_h_ = frame->height;
      last_src_fmt_ = src_fmt;
      last_dst_w_ = dst_w;
      last_dst_h_ = dst_h;
      last_dst_fmt_ = dst_fmt;
      last_bt709_ = bt709;
      last_full_ = full;
    }
    return sws_scale(sws_, src, src_linesize, 0, frame->height, dst, dst_linesize) == dst_h;
  }

  SwsContext *sws_ = nullptr;
  bool colorspace_set_ = false;
  int last_src_w_ = 0, last_src_h_ = 0;
  AVPixelFormat last_src_fmt_ = AV_PIX_FMT_NONE;
  int last_dst_w_ = 0, last_dst_h_ = 0;
  AVPixelFormat last_dst_fmt_ = AV_PIX_FMT_NONE;
  bool last_bt709_ = false;
  int last_full_ = -1;
};

#if FFPLAYER_GL_RENDER

// ─── EGL dma-buf 导入（运行时解析符号，不链接 libEGL） ─────────
class EglDmaBufImporter {
public:
  bool Available(QOpenGLContext *ctx) {
    if (state_ == State::Unknown)
      state_ = Init(ctx) ? State::Ready : State::Disabled;
    return state_ == State::Ready && std::chrono::steady_clock::now() >= retry_at_;
  }

  void Disable() {
    if (state_ == State::Ready) {
      if (++failures_ >= 3) {
        state_ = State::Disabled;
        LOG(WARNING) << "dma-buf zero-copy import failed three times, using mmap upload";
      } else {
        LOG(WARNING) << "dma-buf zero-copy import failed, using mmap upload";
        retry_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      }
    }
  }

  void *Create(const drm::Nv12Layout &l, const AVFrame *frame) {
    int32_t attrs[25];
    size_t n = 0;
    auto push = [&](int32_t k, int32_t v) {
      attrs[n++] = k;
      attrs[n++] = v;
    };
    push(kWidth, l.width);
    push(kHeight, l.height);
    push(kDrmFourcc, static_cast<int32_t>(drm::kFourccNV12));
    push(kPlane0Fd, l.fd[0]);
    push(kPlane0Offset, static_cast<int32_t>(l.offset[0]));
    push(kPlane0Pitch, static_cast<int32_t>(l.pitch[0]));
    push(kPlane1Fd, l.fd[1]);
    push(kPlane1Offset, static_cast<int32_t>(l.offset[1]));
    push(kPlane1Pitch, static_cast<int32_t>(l.pitch[1]));
    const size_t base_size = n;
    if (use_hints_) {
      push(kColorSpaceHint, IsBt709(frame) ? kRec709 : kRec601);
      push(kSampleRangeHint, IsFullRange(frame) ? kFullRange : kNarrowRange);
    }
    attrs[n] = kNone;

    void *image = create_image_(display_, nullptr, kLinuxDmaBuf, nullptr, attrs);
    if (!image && use_hints_) {
      // 部分驱动不认 YUV hint，去掉后重试
      attrs[base_size] = kNone;
      image = create_image_(display_, nullptr, kLinuxDmaBuf, nullptr, attrs);
      if (image)
        use_hints_ = false;
    }
    return image;
  }

  void Destroy(void *image) {
    if (image && destroy_image_)
      destroy_image_(display_, image);
  }

  void BindToBoundTexture(void *image) {
    image_target_texture_(GL_TEXTURE_EXTERNAL_OES, image);
  }

private:
  enum class State { Unknown, Ready, Disabled };

  using Proc = void (*)();
  using GetProcAddressFn = Proc (*)(const char *);
  using GetCurrentDisplayFn = void *(*)();
  using QueryStringFn = const char *(*)(void *, int32_t);
  using CreateImageFn = void *(*)(void *, void *, uint32_t, void *,
                                  const int32_t *);
  using DestroyImageFn = uint32_t (*)(void *, void *);
  using ImageTargetTextureFn = void (*)(uint32_t, void *);

  // EGL_EXT_image_dma_buf_import
  static constexpr int32_t kNone = 0x3038;
  static constexpr int32_t kExtensions = 0x3055;
  static constexpr int32_t kHeight = 0x3056;
  static constexpr int32_t kWidth = 0x3057;
  static constexpr uint32_t kLinuxDmaBuf = 0x3270;
  static constexpr int32_t kDrmFourcc = 0x3271;
  static constexpr int32_t kPlane0Fd = 0x3272;
  static constexpr int32_t kPlane0Offset = 0x3273;
  static constexpr int32_t kPlane0Pitch = 0x3274;
  static constexpr int32_t kPlane1Fd = 0x3275;
  static constexpr int32_t kPlane1Offset = 0x3276;
  static constexpr int32_t kPlane1Pitch = 0x3277;
  static constexpr int32_t kColorSpaceHint = 0x327B;
  static constexpr int32_t kSampleRangeHint = 0x327C;
  static constexpr int32_t kRec601 = 0x327F;
  static constexpr int32_t kRec709 = 0x3280;
  static constexpr int32_t kFullRange = 0x3282;
  static constexpr int32_t kNarrowRange = 0x3283;

  template <typename T> static T Sym(const char *name) {
    return reinterpret_cast<T>(dlsym(RTLD_DEFAULT, name));
  }

  bool Init(QOpenGLContext *ctx) {
    if (EnvDisabled("FFPLAYER_ZEROCOPY"))
      return false;
    if (!ctx->hasExtension("GL_OES_EGL_image_external")) {
      LOG(INFO) << "GL_OES_EGL_image_external missing, zero-copy disabled";
      return false;
    }

    // 只用 EGL 自己的入口：GLX 平台下 eglGetCurrentDisplay 会返回空，自然禁用
    auto get_display = Sym<GetCurrentDisplayFn>("eglGetCurrentDisplay");
    auto query_string = Sym<QueryStringFn>("eglQueryString");
    auto get_proc = Sym<GetProcAddressFn>("eglGetProcAddress");
    if (!get_display || !query_string || !get_proc)
      return false;

    display_ = get_display();
    if (!display_)
      return false;
    const char *exts = query_string(display_, kExtensions);
    if (!exts || !std::strstr(exts, "EGL_EXT_image_dma_buf_import")) {
      LOG(INFO) << "EGL_EXT_image_dma_buf_import missing, zero-copy disabled";
      return false;
    }

    create_image_ =
        reinterpret_cast<CreateImageFn>(get_proc("eglCreateImageKHR"));
    destroy_image_ =
        reinterpret_cast<DestroyImageFn>(get_proc("eglDestroyImageKHR"));
    image_target_texture_ = reinterpret_cast<ImageTargetTextureFn>(
        get_proc("glEGLImageTargetTexture2DOES"));
    if (!create_image_ || !destroy_image_ || !image_target_texture_)
      return false;

    failures_ = 0;
    LOG(INFO) << "dma-buf zero-copy rendering enabled";
    return true;
  }

  State state_ = State::Unknown;
  bool use_hints_ = true;
  int failures_ = 0;
  void *display_ = nullptr;
  CreateImageFn create_image_ = nullptr;
  DestroyImageFn destroy_image_ = nullptr;
  ImageTargetTextureFn image_target_texture_ = nullptr;
  std::chrono::steady_clock::time_point retry_at_{};
};

// ─── 材质与着色器 ────────────────────────────────────
enum class GlVideoMode { I420 = 0, NV12 = 1, External = 2 };

// ── PENMODS PATCH: 缩小采样 ─────────────────────────────────────────────
// 上游只做一次 GL_LINEAR 采样（无 mipmap），视频分辨率高于屏幕时每输出像素只
// 采 2×2 纹素，高频折叠成摩尔纹（1080p→302×170 实测高频能量是正确缩放的 13 倍，
// 观感像被"锐化"）。这里在缩小时按 footprint 做 N×N 抽样。
//   - 抽样次数上限按纹理数分配：External（硬解零拷贝，单纹理）8，
//     NV12 6，I420 5，保证每像素纹理采样数都在 ~75 以内。
//   - 放大（taps<1.5）时着色器直接走原单次采样，行为与上游一致。
// 详见 external/ffmpeg-player/UPSTREAM.md 与 doc/FFMPEG_PLAYER_ANALYSIS.md。
inline int MaxTapsForMode(GlVideoMode mode) {
  switch (mode) {
  case GlVideoMode::External:
    return 8;
  case GlVideoMode::NV12:
    return 6;
  default:
    return 5;
  }
}

// 色度平面分辨率为亮度的一半：对 GL_LINEAR (ceil(M/2) -> ceil(M/4)) 与
// GL_NEAREST (ceil(M) -> ceil(M/2))，色度抽样数恒等于 (luma + 1) / 2。
inline int ChromaTaps(int luma_taps) {
  return std::max(1, (luma_taps + 1) / 2);
}

inline std::string FormatGlFloat(double value) {
  std::ostringstream oss;
  oss.imbue(std::locale::classic());
  oss << std::fixed << std::setprecision(9) << value;
  return oss.str();
}
// ── PENMODS PATCH end ──────────────────────────────────────────────────

class GlVideoMaterial : public QSGMaterial {
public:
  explicit GlVideoMaterial(GlVideoMode mode, bool multisampling = true, int samples = 1)
      : mode_(mode), multisampling_(multisampling), samples_(samples) {}

  QSGMaterialType *type() const override {
    static QSGMaterialType types[3][9];
    return &types[static_cast<int>(mode_)][samples_];
  }
  QSGMaterialShader *createShader() const override;

  GlVideoMode mode() const { return mode_; }
  bool multisampling() const { return multisampling_; }
  int samples() const { return samples_; }

  bool smooth = true;
  GLuint textures[3] = {0, 0, 0};
  QVector2D crop[3] = {QVector2D(1, 1), QVector2D(1, 1), QVector2D(1, 1)};
  QMatrix4x4 color_matrix;
  // PENMODS PATCH: 缩小时的多点抽样步长（色度独立步长）
  QVector2D tap_step = QVector2D(0, 0);
  QVector2D chroma_tap_step = QVector2D(0, 0);

private:
  GlVideoMode mode_;
  bool multisampling_;
  int samples_;
};

class GlVideoShader : public QSGMaterialShader {
public:
  explicit GlVideoShader(GlVideoMode mode, bool multisampling, int samples)
      : mode_(mode), multisampling_(multisampling), samples_(samples),
        chroma_samples_(ChromaTaps(samples)), source_(BuildFragmentShader()) {}

  char const *const *attributeNames() const override {
    static const char *const names[] = {"a_position", "a_texcoord", nullptr};
    return names;
  }

  void updateState(const RenderState &state, QSGMaterial *new_material,
                   QSGMaterial *) override {
    QOpenGLShaderProgram *p = program();
    if (state.isMatrixDirty())
      p->setUniformValue(matrix_loc_, state.combinedMatrix());
    if (state.isOpacityDirty())
      p->setUniformValue(opacity_loc_, state.opacity());

    auto *m = static_cast<GlVideoMaterial *>(new_material);
    QOpenGLFunctions *f = QOpenGLContext::currentContext()->functions();
    const GLenum target =
        mode_ == GlVideoMode::External ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D;
    const int planes = PlaneCount();
    // 逆序绑定，结束时活动单元停在 0（Qt 默认假设）；过滤模式由 GlVideoNode 按需设置
    for (int i = planes - 1; i >= 0; --i) {
      f->glActiveTexture(GL_TEXTURE0 + i);
      f->glBindTexture(target, m->textures[i]);
      p->setUniformValue(tex_loc_[i], i);
      p->setUniformValue(crop_loc_[i], m->crop[i]);
    }
    if (mode_ != GlVideoMode::External)
      p->setUniformValue(color_loc_, m->color_matrix);
    // PENMODS PATCH: 缩小时的抽样步长
    if (multisampling_) {
      p->setUniformValue(tap_step_loc_, m->tap_step);
      if (chroma_tap_step_loc_ >= 0)
        p->setUniformValue(chroma_tap_step_loc_, m->chroma_tap_step);
    }
  }

protected:
  const char *vertexShader() const override {
    return "attribute highp vec4 a_position;\n"
           "attribute highp vec2 a_texcoord;\n"
           "uniform highp mat4 qt_Matrix;\n"
           "varying highp vec2 v_texcoord;\n"
           "void main() {\n"
           "  v_texcoord = a_texcoord;\n"
           "  gl_Position = qt_Matrix * a_position;\n"
           "}\n";
  }

  // Qt caches these shaders by sampler layout and multi-tap/single-fetch material type.
  const char *fragmentShader() const override {
    return source_.c_str();
  }

  // PENMODS PATCH: 单次采样 vs 缩小时的 N×N 增量平均（坐标外提 + mediump 累加 + 常量倒数）
  static std::string PlaneTapFunction(const char *ret, const char *name,
                                      const char *sampler, const char *swizzle,
                                      const char *zero, int tap_count,
                                      const char *step_uniform) {
    std::string s;
    s += ret;
    s += " ";
    s += name;
    s += "(";
    s += sampler;
    s += " t, highp vec2 uv, highp vec2 cs) {\n";
    if (tap_count <= 1) {
      s += std::string("  return texture2D(t, uv * cs)") + swizzle + ";\n}\n";
      return s;
    }
    const std::string half = FormatGlFloat((tap_count - 1) * 0.5);
    const std::string inv_count = FormatGlFloat(1.0 / static_cast<double>(tap_count * tap_count));
    s += std::string("  highp vec2 step_uv = ") + step_uniform + " * cs;\n";
    s += "  highp vec2 p = uv * cs - step_uv * " + half + ";\n";
    s += std::string("  ") + ret + " acc = " + zero + ";\n";
    s += "  for (int y = 0; y < " + std::to_string(tap_count) + "; ++y) {\n";
    s += "    highp vec2 q = p;\n";
    s += "    for (int x = 0; x < " + std::to_string(tap_count) + "; ++x) {\n";
    s += std::string("      acc += texture2D(t, q)") + swizzle + ";\n";
    s += "      q.x += step_uv.x;\n";
    s += "    }\n";
    s += "    p.y += step_uv.y;\n";
    s += "  }\n";
    s += "  return acc * " + inv_count + ";\n";
    s += "}\n";
    return s;
  }

  std::string BuildFragmentShader() const {
    const bool external = (mode_ == GlVideoMode::External);
    const char *sampler = external ? "samplerExternalOES" : "sampler2D";
    const int luma_taps = multisampling_ ? samples_ : 1;
    const int chroma_taps = multisampling_ ? chroma_samples_ : 1;
    std::string s;
    if (external)
      s += "#extension GL_OES_EGL_image_external : require\n";
    s += "#ifdef GL_ES\nprecision highp float;\n#endif\n";
    s += "varying highp vec2 v_texcoord;\n";
    s += "uniform lowp float opacity;\n";
    if (luma_taps > 1)
      s += "uniform highp vec2 tap_step;\n";
    if (!external && chroma_taps > 1)
      s += "uniform highp vec2 chroma_tap_step;\n";
    for (int i = 0; i < PlaneCount(); ++i)
      s += std::string("uniform ") + sampler + " tex" + std::to_string(i) + ";\n";
    for (int i = 0; i < PlaneCount(); ++i)
      s += "uniform highp vec2 crop" + std::to_string(i) + ";\n";
    if (!external)
      s += "uniform mediump mat4 color_matrix;\n";
    if (!external)
      s += PlaneTapFunction("mediump float", "planeTap1", "sampler2D", ".r", "0.0",
                            luma_taps, "tap_step");
    if (mode_ == GlVideoMode::I420)
      s += PlaneTapFunction("mediump float", "planeTap1Chroma", "sampler2D", ".r", "0.0",
                            chroma_taps, "chroma_tap_step");
    if (mode_ == GlVideoMode::NV12)
      s += PlaneTapFunction("mediump vec2", "planeTap2", "sampler2D", ".ra", "vec2(0.0)",
                            chroma_taps, "chroma_tap_step");
    if (external)
      s += PlaneTapFunction("mediump vec3", "planeTap3", sampler, ".rgb", "vec3(0.0)",
                            luma_taps, "tap_step");
    s += "void main() {\n";
    switch (mode_) {
    case GlVideoMode::I420:
      s += "  mediump vec4 yuv = vec4(planeTap1(tex0, v_texcoord, crop0),\n"
           "                          planeTap1Chroma(tex1, v_texcoord, crop1),\n"
           "                          planeTap1Chroma(tex2, v_texcoord, crop2),\n"
           "                          1.0);\n";
      break;
    case GlVideoMode::NV12:
      s += "  mediump vec4 yuv = vec4(planeTap1(tex0, v_texcoord, crop0),\n"
           "                          planeTap2(tex1, v_texcoord, crop1),\n"
           "                          1.0);\n";
      break;
    case GlVideoMode::External:
      s += "  gl_FragColor = vec4(planeTap3(tex0, v_texcoord, crop0), 1.0) * opacity;\n";
      break;
    }
    if (!external)
      s += "  gl_FragColor = vec4((color_matrix * yuv).rgb, 1.0) * opacity;\n";
    s += "}\n";
    return s;
  }

  void initialize() override {
    static const char *const tex_names[3] = {"tex0", "tex1", "tex2"};
    static const char *const crop_names[3] = {"crop0", "crop1", "crop2"};
    QOpenGLShaderProgram *p = program();
    matrix_loc_ = p->uniformLocation("qt_Matrix");
    opacity_loc_ = p->uniformLocation("opacity");
    color_loc_ = p->uniformLocation("color_matrix");
    tap_step_loc_ = p->uniformLocation("tap_step");
    chroma_tap_step_loc_ = p->uniformLocation("chroma_tap_step");
    for (int i = 0; i < PlaneCount(); ++i) {
      tex_loc_[i] = p->uniformLocation(tex_names[i]);
      crop_loc_[i] = p->uniformLocation(crop_names[i]);
    }
  }

private:
  int PlaneCount() const {
    return mode_ == GlVideoMode::I420 ? 3 : mode_ == GlVideoMode::NV12 ? 2 : 1;
  }

  GlVideoMode mode_;
  bool multisampling_;
  int samples_;
  int chroma_samples_;
  const std::string source_;
  int matrix_loc_ = -1;
  int opacity_loc_ = -1;
  int color_loc_ = -1;
  int tex_loc_[3] = {-1, -1, -1};
  int crop_loc_[3] = {-1, -1, -1};
  // PENMODS PATCH
  int tap_step_loc_ = -1;
  int chroma_tap_step_loc_ = -1;
};

inline QSGMaterialShader *GlVideoMaterial::createShader() const {
  return new GlVideoShader(mode_, samples_ > 1, samples_);
}

// ─── GL 视频节点：纹理上传与生命周期管理 ─────────────────
class GlVideoNode : public QSGGeometryNode {
public:
  GlVideoNode()
      : geometry_(QSGGeometry::defaultAttributes_TexturedPoint2D(), 4) {
    QSGGeometry::updateTexturedRectGeometry(&geometry_, rect_,
                                            QRectF(0, 0, 1, 1));
    setGeometry(&geometry_);
    setFlag(QSGNode::OwnsMaterial, true);
  }

  ~GlVideoNode() override {
    ShutdownTrace trace("gl-node-destroy", this);
    if (QOpenGLContext *ctx = QOpenGLContext::currentContext()) {
      QOpenGLFunctions *f = ctx->functions();
      for (Plane &p : planes_) {
        if (p.id)
          f->glDeleteTextures(1, &p.id);
      }
      if (oes_texture_)
        f->glDeleteTextures(1, &oes_texture_);
    }
    trace.Step("gl-textures-deleted");
    ReleaseHeld(0, true);
    RetireFrame(rga_held_);
    trace.Step("egl-images-retired");
    RetireFrame(scratch_);
  }

  // Called only on the spare slot, before changing its layout or sampling.
  // Keep the last EGL frame through the first NV12 upload. On the next
  // reuse this slot has already stopped displaying the external texture.
  void PrepareForReuse() {
    if (!held_.empty() && material_ && material_->mode() != GlVideoMode::External) {
      if (auto *ctx = QOpenGLContext::currentContext()) {
        // The OES texture also keeps a reference to its bound dma-buf.
        if (oes_texture_) {
          ctx->functions()->glDeleteTextures(1, &oes_texture_);
          oes_texture_ = 0;
          oes_verified_ = false;
        }
        ReleaseHeld(0);
      }
    }
    RetireFrame(rga_held_);
  }

  // 接管 frame 所有权；返回是否成功更新了画面
  bool SetFrame(AVFrame *frame) {
    // 记录实际上传纹理尺寸（RGA2 预缩放后最多为两倍显示尺寸）。
    uploaded_w_ = frame->width;
    uploaded_h_ = frame->height;
    const bool ok = UploadFrame(frame);
    if (ok) {
      tex_w_ = uploaded_w_;
      tex_h_ = uploaded_h_;
      UpdateTapParams();
    }
    return ok;
  }

  void SetSampling(bool downsampling, bool smooth) {
    const bool multisampling = downsampling;
    // Texture filtering is independent of multi-tap downsampling.
    if (multisampling_ == multisampling && smooth_ == smooth)
      return;
    const bool filter_changed = (smooth_ != smooth);
    multisampling_ = multisampling;
    smooth_ = smooth;
    if (filter_changed) {
      if (QOpenGLContext *ctx = QOpenGLContext::currentContext())
        SyncTextureFilters(ctx->functions());
    }
    if (ReuploadHeldRgaIfNeeded())
      return;
    if (material_)
      UpdateTapParams();
  }

  // PENMODS PATCH: rect / dpr 变化时重算抽样参数（devicePixel 下的显示尺寸）
  void SetRect(const QRectF &rect, qreal dpr) {
    if (rect == rect_ && dpr == dpr_) {
      return;
    }
    rect_ = rect;
    dpr_ = dpr;
    if (!ReuploadHeldRgaIfNeeded())
      UpdateTapParams();
    QSGGeometry::updateTexturedRectGeometry(&geometry_, rect,
                                            QRectF(0, 0, 1, 1));
    markDirty(QSGNode::DirtyGeometry);
  }

private:
  bool ReuploadHeldRgaIfNeeded() {
    if (!rga_held_ || !QOpenGLContext::currentContext())
      return false;
    const int disp_w = static_cast<int>(std::lround(std::max<qreal>(1.0, rect_.width() * dpr_)));
    const int disp_h = static_cast<int>(std::lround(std::max<qreal>(1.0, rect_.height() * dpr_)));
    const int want_w = std::min(rga_held_->width, disp_w * 2);
    const int want_h = std::min(rga_held_->height, disp_h * 2);
    const bool need_full = !multisampling_ || !smooth_;
    const bool grew = (want_w > tex_w_ + 4 && tex_w_ < rga_held_->width) ||
                      (want_h > tex_h_ + 4 && tex_h_ < rga_held_->height);
    if (!need_full && !grew)
      return false;
    AVFrame *src = rga_held_;
    rga_held_ = nullptr;
    return SetFrame(src);
  }

  bool UploadFrame(AVFrame *frame) {
    QOpenGLContext *ctx = QOpenGLContext::currentContext();
    if (!ctx) {
      if (frame->format == AV_PIX_FMT_DRM_PRIME)
        RetireFrame(frame);
      else
        av_frame_free(&frame);
      return false;
    }
    QOpenGLFunctions *f = ctx->functions();

    if (frame->format == AV_PIX_FMT_DRM_PRIME) {
      drm::Nv12Layout layout;
      if (!drm::GetNv12Layout(frame, layout)) {
        RetireFrame(frame);
        return false;
      }
      // 缩小时优先走 RGA2 硬件 NV12->NV12 预缩放到 2× 显示尺寸（仅缩率 > 2.2× 时启用）：
      //   1. NV12 的 UV 色度平面保持在 1× 显示分辨率（等效 4:4:4 满色度），避免 1× 预缩放砍半色度发糊；
      //   2. 传给 GL 的缩率严格 <= 2.0×，着色器仍走 1×1 单次 GL_LINEAR 采样，兼具硬件 2×2 抗混叠与零二次模糊；
      //   3. 每个渲染槽保留 1 帧原图供暂停缩放或窗口变大时无损还原。
      if (multisampling_ && smooth_ && rga_.Available()) {
        const qreal disp_wf = rect_.width() * dpr_;
        const qreal disp_hf = rect_.height() * dpr_;
        if (disp_wf >= 2.0 && disp_hf >= 2.0) {
          const double minify = std::max(static_cast<double>(layout.width) / disp_wf,
                                         static_cast<double>(layout.height) / disp_hf);
          const int target_w = std::max(2, static_cast<int>(std::floor(disp_wf * 2.0)) & ~1);
          const int target_h = std::max(2, static_cast<int>(std::floor(disp_hf * 2.0)) & ~1);
          RgaScaler::Output scaled;
          if (minify > 2.2 && rga_.ScaleDmaBufNv12(layout, target_w, target_h, scaled)) {
            if (UploadNv12Sized(f, frame, scaled.width, scaled.height,
                                scaled.data, scaled.linesize)) {
              uploaded_w_ = scaled.width;
              uploaded_h_ = scaled.height;
              rga_held_ = frame;
              return true;
            }
          }
        }
      }
      RetireFrame(rga_held_);
      if (importer_.Available(ctx) && UploadExternal(f, frame, layout))
        return true; // frame 已由 held_ 持有

      drm::Nv12Mapping mapping(layout);
      const bool ok = mapping.ok() &&
                      UploadNv12(f, frame, mapping.data, mapping.linesize);
      RetireFrame(frame);
      return ok;
    }

    RetireFrame(rga_held_);

    bool ok = false;
    switch (frame->format) {
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
      ok = UploadI420(f, frame);
      break;
    case AV_PIX_FMT_NV12: {
      const uint8_t *data[2] = {frame->data[0], frame->data[1]};
      ok = UploadNv12(f, frame, data, frame->linesize);
      break;
    }
    default:
      if (!scratch_)
        scratch_ = av_frame_alloc();
      ok = scratch_ && converter_.ToI420(frame, scratch_) &&
           UploadI420(f, scratch_);
      break;
    }
    av_frame_free(&frame);
    return ok;
  }

  // PENMODS PATCH: 由纹理尺寸 / 显示尺寸（devicePixel）算出缩小的 N×N 抽样参数。
  // 当 smooth_(GL_LINEAR) 启用时，硬件双线性滤波单次即可覆盖 2×2 纹素，仅需 ceil(minify/2) 次抽样；
  // 色度平面分辨率减半，仅需 ChromaTaps(samples) = (samples + 1) / 2 次抽样。
  void UpdateTapParams() {
    if (!material_)
      return;
    const qreal w = std::max<qreal>(1.0, rect_.width() * dpr_);
    const qreal h = std::max<qreal>(1.0, rect_.height() * dpr_);
    int samples = 1;
    if (multisampling_ && tex_w_ > 0 && tex_h_ > 0) {
      const double minify =
          std::max(static_cast<double>(tex_w_) / w, static_cast<double>(tex_h_) / h);
      const double threshold = smooth_ ? 2.02 : 1.02;
      if (minify > threshold) {
        const double needed = smooth_ ? std::ceil(minify * 0.5) : std::ceil(minify);
        samples = std::clamp(static_cast<int>(needed), 1, MaxTapsForMode(material_->mode()));
      }
    }
    const int chroma_samples = ChromaTaps(samples);
    sample_count_ = samples;
    EnsureMaterial(material_->mode());
    material_->tap_step =
        QVector2D(static_cast<float>(1.0 / (w * samples)),
                  static_cast<float>(1.0 / (h * samples)));
    material_->chroma_tap_step =
        QVector2D(static_cast<float>(1.0 / (w * chroma_samples)),
                  static_cast<float>(1.0 / (h * chroma_samples)));
    // PENMODS PATCH: 参数变化时打一行日志，便于在设备上确认自适应抽样
    const int dw = static_cast<int>(std::lround(w));
    const int dh = static_cast<int>(std::lround(h));
    if (samples != logged_taps_ || tex_w_ != logged_src_w_ || dw != logged_dst_w_) {
      logged_taps_ = samples;
      logged_src_w_ = tex_w_;
      logged_dst_w_ = dw;
      LOG(INFO) << "Video downsample: taps=" << samples << "x" << samples
                << " chroma=" << chroma_samples << "x" << chroma_samples
                << " source=" << tex_w_ << "x" << tex_h_ << " display=" << dw
                << "x" << dh;
    }
    markDirty(QSGNode::DirtyMaterial);
  }

private:
  struct Plane {
    GLuint id = 0;
    int width = 0;
    int height = 0;
    GLenum format = 0;
    bool smooth = true;
  };

  struct HeldFrame {
    AVFrame *frame;
    void *image;
  };

  GlVideoMaterial *EnsureMaterial(GlVideoMode mode) {
    const int effective_samples =
        multisampling_ ? std::clamp(sample_count_, 1, MaxTapsForMode(mode)) : 1;
    const bool effective_multi = effective_samples > 1;
    if (!material_ || material_->mode() != mode ||
        material_->multisampling() != effective_multi ||
        material_->samples() != effective_samples) {
      auto *replacement = new GlVideoMaterial(mode, effective_multi, effective_samples);
      if (material_ && material_->mode() == mode) {
        // A paused frame has no upload to repopulate these after a shader switch.
        std::copy(std::begin(material_->textures), std::end(material_->textures), replacement->textures);
        std::copy(std::begin(material_->crop), std::end(material_->crop), replacement->crop);
        replacement->color_matrix = material_->color_matrix;
      }
      material_ = replacement;
      setMaterial(material_); // OwnsMaterial：旧材质自动删除
    }
    material_->smooth = smooth_;
    markDirty(QSGNode::DirtyMaterial);
    return material_;
  }

  static void InitTexture(QOpenGLFunctions *f, GLenum target, GLuint &id, bool smooth) {
    f->glGenTextures(1, &id);
    f->glBindTexture(target, id);
    const GLint filter = smooth ? GL_LINEAR : GL_NEAREST;
    f->glTexParameteri(target, GL_TEXTURE_MIN_FILTER, filter);
    f->glTexParameteri(target, GL_TEXTURE_MAG_FILTER, filter);
    f->glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    f->glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  }

  void SyncTextureFilters(QOpenGLFunctions *f) {
    const GLint filter = smooth_ ? GL_LINEAR : GL_NEAREST;
    for (Plane &p : planes_) {
      if (p.id && p.smooth != smooth_) {
        f->glBindTexture(GL_TEXTURE_2D, p.id);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        p.smooth = smooth_;
      }
    }
    if (oes_texture_ && oes_smooth_ != smooth_) {
      f->glBindTexture(GL_TEXTURE_EXTERNAL_OES, oes_texture_);
      f->glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, filter);
      f->glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, filter);
      oes_smooth_ = smooth_;
    }
  }

  // 按 linesize 整行上传（纹理宽度 = stride），用 crop 裁掉对齐填充，
  // 避免 GLES2 缺少 GL_UNPACK_ROW_LENGTH 时逐行拷贝。
  static QVector2D UploadPlane(QOpenGLFunctions *f, Plane &plane,
                               GLenum format, int bytes_per_texel,
                               const uint8_t *data, int linesize, int width,
                               int height, bool smooth) {
    const bool whole = linesize >= width * bytes_per_texel &&
                       linesize % bytes_per_texel == 0;
    const int tex_w = whole ? linesize / bytes_per_texel : width;

    if (!plane.id) {
      InitTexture(f, GL_TEXTURE_2D, plane.id, smooth);
      plane.smooth = smooth;
    } else {
      f->glBindTexture(GL_TEXTURE_2D, plane.id);
      if (plane.smooth != smooth) {
        const GLint filter = smooth ? GL_LINEAR : GL_NEAREST;
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        plane.smooth = smooth;
      }
    }

    f->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    const bool realloc = plane.width != tex_w || plane.height != height ||
                         plane.format != format;
    if (whole) {
      if (realloc)
        f->glTexImage2D(GL_TEXTURE_2D, 0, format, tex_w, height, 0, format,
                        GL_UNSIGNED_BYTE, data);
      else
        f->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tex_w, height, format,
                           GL_UNSIGNED_BYTE, data);
    } else {
      if (realloc)
        f->glTexImage2D(GL_TEXTURE_2D, 0, format, tex_w, height, 0, format,
                        GL_UNSIGNED_BYTE, nullptr);
      for (int y = 0; y < height; ++y)
        f->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y, width, 1, format,
                           GL_UNSIGNED_BYTE, data + y * linesize);
    }
    f->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    plane.width = tex_w;
    plane.height = height;
    plane.format = format;
    // 有填充时收进半个纹素，避免线性过滤采到填充区出现边缘色带
    const float cx = tex_w > width ? (width - 0.5f) / tex_w : 1.0f;
    return QVector2D(cx, 1.0f);
  }

  bool UploadI420(QOpenGLFunctions *f, const AVFrame *frame) {
    if (frame->linesize[0] <= 0 || frame->linesize[1] <= 0 ||
        frame->linesize[2] <= 0)
      return false;
    const int w = frame->width, h = frame->height;
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    GlVideoMaterial *m = EnsureMaterial(GlVideoMode::I420);
    m->crop[0] = UploadPlane(f, planes_[0], GL_LUMINANCE, 1, frame->data[0],
                             frame->linesize[0], w, h, smooth_);
    m->crop[1] = UploadPlane(f, planes_[1], GL_LUMINANCE, 1, frame->data[1],
                             frame->linesize[1], cw, ch, smooth_);
    m->crop[2] = UploadPlane(f, planes_[2], GL_LUMINANCE, 1, frame->data[2],
                             frame->linesize[2], cw, ch, smooth_);
    for (int i = 0; i < 3; ++i)
      m->textures[i] = planes_[i].id;
    m->color_matrix = YuvToRgbMatrix(frame);
    ReleaseHeld(1);
    return true;
  }

  bool UploadNv12(QOpenGLFunctions *f, const AVFrame *frame,
                  const uint8_t *const data[2], const int linesize[2]) {
    return UploadNv12Sized(f, frame, frame->width, frame->height, data, linesize);
  }

  bool UploadNv12Sized(QOpenGLFunctions *f, const AVFrame *frame, int w, int h,
                       const uint8_t *const data[2], const int linesize[2]) {
    if (linesize[0] <= 0 || linesize[1] <= 0 || w <= 0 || h <= 0)
      return false;
    GlVideoMaterial *m = EnsureMaterial(GlVideoMode::NV12);
    m->crop[0] = UploadPlane(f, planes_[0], GL_LUMINANCE, 1, data[0],
                             linesize[0], w, h, smooth_);
    m->crop[1] = UploadPlane(f, planes_[1], GL_LUMINANCE_ALPHA, 2, data[1],
                             linesize[1], (w + 1) / 2, (h + 1) / 2, smooth_);
    m->textures[0] = planes_[0].id;
    m->textures[1] = planes_[1].id;
    m->color_matrix = YuvToRgbMatrix(frame);
    ReleaseHeld(1);
    return true;
  }

  // 零拷贝：成功时接管 frame（保持 dma-buf 存活直到 GPU 不再使用）
  bool UploadExternal(QOpenGLFunctions *f, AVFrame *frame,
                      const drm::Nv12Layout &layout) {
    void *image = importer_.Create(layout, frame);
    if (!image) {
      oes_verified_ = false;
      importer_.Disable();
      return false;
    }

    if (!oes_texture_) {
      InitTexture(f, GL_TEXTURE_EXTERNAL_OES, oes_texture_, smooth_);
      oes_smooth_ = smooth_;
    } else {
      f->glBindTexture(GL_TEXTURE_EXTERNAL_OES, oes_texture_);
      if (oes_smooth_ != smooth_) {
        const GLint filter = smooth_ ? GL_LINEAR : GL_NEAREST;
        f->glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, filter);
        f->glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, filter);
        oes_smooth_ = smooth_;
      }
    }

    const bool layout_changed =
        layout.width != oes_w_ || layout.height != oes_h_ ||
        layout.pitch[0] != oes_pitch0_ || layout.pitch[1] != oes_pitch1_ ||
        layout.offset[1] != oes_offset1_;
    if (!oes_verified_ || layout_changed) {
      for (int i = 0; i < 8 && f->glGetError() != GL_NO_ERROR; ++i) {
      }
      importer_.BindToBoundTexture(image);
      if (f->glGetError() != GL_NO_ERROR) {
        oes_verified_ = false;
        importer_.Destroy(image);
        importer_.Disable();
        return false;
      }
      oes_verified_ = true;
      oes_w_ = layout.width;
      oes_h_ = layout.height;
      oes_pitch0_ = layout.pitch[0];
      oes_pitch1_ = layout.pitch[1];
      oes_offset1_ = layout.offset[1];
    } else {
      importer_.BindToBoundTexture(image);
    }

    GlVideoMaterial *m = EnsureMaterial(GlVideoMode::External);
    m->textures[0] = oes_texture_;
    m->crop[0] = QVector2D(1, 1);

    held_.push_back({frame, image});
    // 保留最近 2 帧：上一帧可能仍在 GPU 流水线中被采样
    ReleaseHeld(2);
    return true;
  }

  void ReleaseHeld(size_t keep, bool retiring = false) {
    while (held_.size() > keep) {
      HeldFrame h = held_.front();
      held_.pop_front();
      {
        ShutdownTrace trace("egl-image-destroy", h.image, retiring);
        importer_.Destroy(h.image);
      }
      // 始终将 DRM_PRIME 帧交由后台线程释放，避免 MPP buffer 归还阻塞 GUI 同步期。
      RetireFrame(h.frame);
    }
  }

  QSGGeometry geometry_;
  bool multisampling_ = true, smooth_ = true;
  QRectF rect_;
  GlVideoMaterial *material_ = nullptr;
  // PENMODS PATCH: 抽样参数所需的状态
  qreal dpr_ = 1.0;
  int tex_w_ = 0;
  int tex_h_ = 0;
  int sample_count_ = 1;
  int logged_taps_ = -1;
  int logged_src_w_ = -1;
  int logged_dst_w_ = -1;
  Plane planes_[3];
  GLuint oes_texture_ = 0;
  bool oes_smooth_ = true;
  bool oes_verified_ = false;
  int oes_w_ = 0;
  int oes_h_ = 0;
  ptrdiff_t oes_pitch0_ = 0;
  ptrdiff_t oes_pitch1_ = 0;
  ptrdiff_t oes_offset1_ = 0;
  EglDmaBufImporter importer_;
  RgaScaler rga_;
  AVFrame *rga_held_ = nullptr;
  int uploaded_w_ = 0;
  int uploaded_h_ = 0;
  std::deque<HeldFrame> held_;
  SwsConverter converter_;
  AVFrame *scratch_ = nullptr;
};

#endif // FFPLAYER_GL_RENDER

// ─── 根节点：选择渲染后端，处理旋转与摆放 ────────────────
class VideoRootNode : public QSGTransformNode {
public:
  explicit VideoRootNode(QQuickWindow *window) : window_(window) {
#if FFPLAYER_GL_RENDER
    if (DetectGl(window)) {
      gl_node_ = new GlVideoNode;
      appendChildNode(gl_node_);
      LOG(INFO) << "Video renderer: OpenGL YUV";
      return;
    }
#endif
    tex_node_ = new QSGSimpleTextureNode;
    tex_node_->setFiltering(QSGTexture::Linear);
    tex_node_->setOwnsTexture(true);
    appendChildNode(tex_node_);
    LOG(INFO) << "Video renderer: CPU RGBA";
  }

  ~VideoRootNode() override {
    RetireFrame(cpu_frame_);
  }

  void SetSampling(bool downsampling, bool smooth) {
#if FFPLAYER_GL_RENDER
    if (gl_node_)
      gl_node_->SetSampling(downsampling, smooth);
#endif
    if (downsampling_ != downsampling || smooth_ != smooth) {
      downsampling_ = downsampling;
      smooth_ = smooth;
      cpu_dirty_ = true;
    }
    if (tex_node_) {
      tex_node_->setFiltering(smooth_ ? QSGTexture::Linear : QSGTexture::Nearest);
      tex_node_->markDirty(QSGNode::DirtyMaterial);
    }
  }

  void PrepareForReuse() {
#if FFPLAYER_GL_RENDER
    if (gl_node_)
      gl_node_->PrepareForReuse();
#endif
  }

  // 接管 frame 所有权
  void SetFrame(AVFrame *frame, const QRectF &rect, int rotation, qreal dpr) {
    dpr_ = dpr;
    has_content_ = false;
#if FFPLAYER_GL_RENDER
    if (gl_node_) {
      const Placement p = ComputePlacement(rect, rotation);
      gl_node_->SetRect(p.tex_rect, dpr_);
      if (gl_node_->SetFrame(frame))
        has_content_ = true;
      setMatrix(p.matrix);
      return;
    }
#endif
    // Retain the source, so changing filtering while paused can recover full detail.
    av_frame_free(&cpu_frame_);
    cpu_frame_ = frame;
    cpu_dirty_ = true;
    UpdateCpuTexture(ComputePlacement(rect, rotation).tex_rect);
  }

  bool HasContent() const { return has_content_; }

  void UpdateLayout(const QRectF &rect, int rotation, qreal dpr = 1) {
    dpr_ = dpr;
    const Placement p = ComputePlacement(rect, rotation);
#if FFPLAYER_GL_RENDER
    if (gl_node_)
      gl_node_->SetRect(p.tex_rect, dpr_); // PENMODS PATCH: 多带一个 dpr
#endif
    if (tex_node_) {
      tex_node_->setRect(p.tex_rect);
      UpdateCpuTexture(p.tex_rect);
    }
    setMatrix(p.matrix);
  }

private:
  void UpdateCpuTexture(const QRectF &tex_rect) {
    if (!cpu_frame_)
      return;
    const bool filtered = downsampling_ && smooth_;
    const int dst_w = filtered ? std::clamp(
        static_cast<int>(std::lround(tex_rect.width() * dpr_)), 1, cpu_frame_->width) : cpu_frame_->width;
    const int dst_h = filtered ? std::clamp(
        static_cast<int>(std::lround(tex_rect.height() * dpr_)), 1, cpu_frame_->height) : cpu_frame_->height;
    if (!cpu_dirty_ && image_.width() == dst_w && image_.height() == dst_h)
      return;
    if (converter_.ToRgba(cpu_frame_, dst_w, dst_h, image_)) {
      if (QSGTexture *texture = window_->createTextureFromImage(image_)) {
        tex_node_->setTexture(texture);
        tex_node_->markDirty(QSGNode::DirtyMaterial);
        has_content_ = true;
        cpu_dirty_ = false;
      }
    }
  }

#if FFPLAYER_GL_RENDER
  static bool DetectGl(QQuickWindow *window) {
    if (EnvDisabled("FFPLAYER_GL"))
      return false;
#if QT_VERSION >= QT_VERSION_CHECK(5, 8, 0)
    if (QSGRendererInterface *ri = window->rendererInterface()) {
      if (ri->graphicsApi() != QSGRendererInterface::OpenGL)
        return false;
    }
#else
    Q_UNUSED(window);
#endif
    return QOpenGLContext::currentContext() != nullptr;
  }

  GlVideoNode *gl_node_ = nullptr;
#endif
  QQuickWindow *window_;
  qreal dpr_ = 1;
  bool downsampling_ = true, smooth_ = true, cpu_dirty_ = false;
  AVFrame *cpu_frame_ = nullptr;
  QSGSimpleTextureNode *tex_node_ = nullptr;
  SwsConverter converter_;
  QImage image_;
  bool has_content_ = false;
};

// Two reusable resource sets: preparing an obsolete frame cannot overwrite the
// displayed textures. Commit only relinks nodes; GL and destruction stay outside
// the player's frame mutex.
class VideoRenderSlots : public QSGNode {
public:
  explicit VideoRenderSlots(QQuickWindow *window) : window_(window) {}
  ~VideoRenderSlots() override { delete spare_; }
  void Prepare(AVFrame *frame, const QRectF &rect, int rotation, qreal dpr,
               bool downsampling, bool smooth) {
    if (!spare_) spare_ = new VideoRootNode(window_);
    spare_->PrepareForReuse();
    spare_->SetSampling(downsampling, smooth);
    spare_->SetFrame(frame, rect, rotation, dpr);
    spare_->UpdateLayout(rect, rotation, dpr);
  }
  void Commit() {
    if (!spare_ || !spare_->HasContent()) return;
    if (active_) removeChildNode(active_);
    std::swap(active_, spare_);
    appendChildNode(active_);
  }
  void Update(const QRectF &rect, int rotation, qreal dpr, bool downsampling, bool smooth) {
    if (!active_) return;
    active_->SetSampling(downsampling, smooth);
    active_->UpdateLayout(rect, rotation, dpr);
  }
private:
  QQuickWindow *window_;
  VideoRootNode *active_ = nullptr, *spare_ = nullptr;
};

} // namespace render
} // namespace ffmpeg_player

#endif
