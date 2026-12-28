#ifndef RGA_SCALER_HPP
#define RGA_SCALER_HPP

// ============================================================
// Rockchip RGA2 硬件 2D 预缩放器（直调 /dev/rga ioctl）
//
// 绕过设备自带旧版 /usr/lib/librga.so 的三个已知缺陷：
//   1. ioctl(0x5017) 错误码被吞掉（无法感知硬件失败）
//   2. YUV->RGB 路径硬编码 BT.601 limit（导致 BT.709 视频偏色）
//   3. NormalRgaSetPreScalingMode 死代码
//
// 本实现仅执行 NV12(dma-buf fd) -> NV12(用户态对齐缓冲) 纯几何缩放，
// 不做色彩空间转换，色域矩阵仍由 GL 单次采样着色器精确应用（支持
// BT.709 / BT.601 / Full / Limited），零偏色且将 Mali-G31 着色器
// 退化为 1x1 单次采样。
//
// 环境变量 FFPLAYER_RGA=0 可禁用此路径，自动回退至 EGLImage 零拷贝。
// ============================================================

#include "DrmPrime.hpp"
#include "Logger.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace ffmpeg_player {
namespace render {

class RgaScaler {
public:
  struct Output {
    const uint8_t *data[2] = {nullptr, nullptr};
    int linesize[2] = {0, 0};
    int width = 0;
    int height = 0;
  };

  RgaScaler() = default;
  RgaScaler(const RgaScaler &) = delete;
  RgaScaler &operator=(const RgaScaler &) = delete;

  ~RgaScaler() {
    Close();
    FreeBuffer(dst_buf_, dst_cap_);
    FreeBuffer(mid_buf_, mid_cap_);
  }

  bool Available() {
    if (state_ == State::Unknown)
      state_ = Init() ? State::Ready : State::Disabled;
    return state_ == State::Ready;
  }

  // 将硬解 DRM_PRIME (NV12 dma-buf) 硬件预缩放到目标显示尺寸的 NV12 缓冲。
  // 成功时 out 指向内部复用的缓冲（有效期至下一次调用或析构）。
  bool ScaleDmaBufNv12(const drm::Nv12Layout &layout, int disp_w, int disp_h,
                       Output &out) {
#if !defined(__aarch64__)
    (void)layout;
    (void)disp_w;
    (void)disp_h;
    (void)out;
    return false;
#else
    static_assert(sizeof(void *) == 8, "RGA2 raw ioctl layout requires 64-bit pointers");
    if (!Available())
      return false;

    // 校验 RGA2 对单平面连续 dma-buf NV12 的严格约束：
    //   - Y/UV 共用同一有效 dma-buf fd（>0，避免与 0 编码的用户 VA 混淆），且 Y 偏移为 0
    //   - hor_stride (pitch) 必须 8 字节对齐，ver_stride = offset[1] / pitch 为偶数
    //   - 尺寸在 RGA2 硬件上限（8192）以内，且 dma-buf 大小足够覆盖 NV12 全量数据
    if (layout.fd[0] <= 0 || layout.fd[0] != layout.fd[1] || layout.offset[0] != 0)
      return false;
    if (layout.width <= 0 || layout.height <= 0 ||
        layout.width > kMaxRgaDim || layout.height > kMaxRgaDim)
      return false;
    if (layout.pitch[0] <= 0 || layout.pitch[0] > kMaxRgaDim ||
        layout.pitch[1] != layout.pitch[0])
      return false;
    const int src_vw = static_cast<int>(layout.pitch[0]);
    if (src_vw < layout.width || (src_vw & 7) != 0)
      return false;
    if (layout.offset[1] <= 0 || (layout.offset[1] % layout.pitch[0]) != 0)
      return false;
    const ptrdiff_t src_vh_raw = layout.offset[1] / layout.pitch[0];
    if (src_vh_raw < layout.height || src_vh_raw > kMaxRgaDim || (src_vh_raw & 1) != 0)
      return false;
    const int src_vh = static_cast<int>(src_vh_raw);
    const size_t min_src_bytes =
        static_cast<size_t>(src_vw) * static_cast<size_t>(src_vh) * 3 / 2;
    if (layout.object_size[0] != 0 && layout.object_size[0] < min_src_bytes)
      return false;

    const int src_w = layout.width & ~1;
    const int src_h = layout.height & ~1;
    if (src_w < 4 || src_h < 4)
      return false;

    const int dst_w = std::clamp(disp_w & ~1, 2, src_w);
    const int dst_h = std::clamp(disp_h & ~1, 2, src_h);
    const int dst_vw = (dst_w + 7) & ~7;
    const int dst_vh = (dst_h + 1) & ~1;

    // 超过 4.5x（如 4K -> 604x340）走两级金字塔（先缩至 ~2x 目标尺寸，再缩至目标），
    // 兼顾超 16x 缩放上限与高频抗混叠。
    const bool two_pass =
        (src_w > dst_w * 4 + dst_w / 2) || (src_h > dst_h * 4 + dst_h / 2);

    if (!EnsureBuffer(dst_buf_, dst_cap_, static_cast<size_t>(dst_vw) * dst_vh * 3 / 2))
      return false;

    int ret = -1;
    if (!two_pass) {
      if (src_w > dst_w * 16 || src_h > dst_h * 16)
        return false;
      ret = BlitFdToVa(layout.fd[0], src_w, src_h, src_vw, src_vh,
                       dst_buf_, dst_w, dst_h, dst_vw, dst_vh);
    } else {
      const int mid_w = std::clamp((dst_w * 2) & ~1, dst_w, src_w);
      const int mid_h = std::clamp((dst_h * 2) & ~1, dst_h, src_h);
      const int mid_vw = (mid_w + 7) & ~7;
      const int mid_vh = (mid_h + 1) & ~1;
      if (src_w > mid_w * 16 || src_h > mid_h * 16)
        return false;
      if (!EnsureBuffer(mid_buf_, mid_cap_, static_cast<size_t>(mid_vw) * mid_vh * 3 / 2))
        return false;
      ret = BlitFdToVa(layout.fd[0], src_w, src_h, src_vw, src_vh,
                       mid_buf_, mid_w, mid_h, mid_vw, mid_vh);
      if (ret == 0) {
        ret = BlitVaToVa(mid_buf_, mid_w, mid_h, mid_vw, mid_vh,
                         dst_buf_, dst_w, dst_h, dst_vw, dst_vh);
      }
    }

    if (ret < 0) {
      const int err = errno;
      if (++failures_ >= 3) {
        LOG(WARNING) << "RGA2 ioctl failed three times (errno=" << err
                     << "), disabling hardware pre-scaling";
        Close();
        state_ = State::Disabled;
      } else {
        LOG(WARNING) << "RGA2 ioctl failed (errno=" << err << "), falling back for this frame";
      }
      return false;
    }

    failures_ = 0;
    out.data[0] = dst_buf_;
    out.data[1] = dst_buf_ + static_cast<size_t>(dst_vw) * dst_vh;
    out.linesize[0] = dst_vw;
    out.linesize[1] = dst_vw;
    out.width = dst_w;
    out.height = dst_h;
    return true;
#endif
  }

private:
  enum class State { Unknown, Ready, Disabled };

  // Rockchip RGA2 内核驱动 ioctl 编号与 296 字节 (0x128) rga_req 布局
  // （已对 RK3326 Linux 4.4 / rga2 ver:4.00 实机校验）
  static constexpr unsigned long kIoctlBlitSync = 0x5017;
  static constexpr unsigned long kIoctlGetVersion = 0x501b;
  static constexpr uint32_t kFormatNv12 = 0x0a; // RK_FORMAT_YCbCr_420_SP
  static constexpr size_t kReqSize = 0x128;
  static constexpr int kMaxRgaDim = 8192;

  int IoctlRetry(unsigned long request, void *arg) const {
    int ret = -1;
    do {
      ret = ioctl(fd_, request, arg);
    } while (ret < 0 && errno == EINTR);
    return ret;
  }

  struct RawReq {
    uint8_t bytes[kReqSize];
  };

  static void PutU8(RawReq &r, size_t off, uint8_t v) { r.bytes[off] = v; }
  static void PutU16(RawReq &r, size_t off, uint16_t v) { std::memcpy(r.bytes + off, &v, 2); }
  static void PutU32(RawReq &r, size_t off, uint32_t v) { std::memcpy(r.bytes + off, &v, 4); }
  static void PutU64(RawReq &r, size_t off, uint64_t v) { std::memcpy(r.bytes + off, &v, 8); }

  static void FillCommon(RawReq &req, int sw, int sh, int svw, int svh,
                         uint8_t *dst_y, int dw, int dh, int dvw, int dvh) {
    std::memset(&req, 0, sizeof(req));
    // render_mode = 0 (bitblt)
    PutU8(req, 0x00, 0);
    // src 几何与格式
    PutU32(req, 0x20, kFormatNv12);
    PutU16(req, 0x24, static_cast<uint16_t>(sw));
    PutU16(req, 0x26, static_cast<uint16_t>(sh));
    PutU16(req, 0x2c, static_cast<uint16_t>(svw));
    PutU16(req, 0x2e, static_cast<uint16_t>(svh));
    // dst VA 地址、几何与格式
    const uint64_t dst_y_va = reinterpret_cast<uint64_t>(dst_y);
    const uint64_t dst_uv_va = dst_y_va + static_cast<uint64_t>(dvw) * dvh;
    PutU64(req, 0x38, 0);
    PutU64(req, 0x40, dst_y_va);
    PutU64(req, 0x48, dst_uv_va);
    PutU32(req, 0x50, kFormatNv12);
    PutU16(req, 0x54, static_cast<uint16_t>(dw));
    PutU16(req, 0x56, static_cast<uint16_t>(dh));
    PutU16(req, 0x5c, static_cast<uint16_t>(dvw));
    PutU16(req, 0x5e, static_cast<uint16_t>(dvh));
    // clip 区域
    PutU16(req, 0xa8, 0);
    PutU16(req, 0xaa, static_cast<uint16_t>(dvw - 1));
    PutU16(req, 0xac, 0);
    PutU16(req, 0xae, static_cast<uint16_t>(dvh - 1));
    // 0 度矩阵：sin=0, cos=65536 (0x10000)
    PutU32(req, 0xb0, 0);
    PutU32(req, 0xb4, 65536);
    // scale_mode=1（双线性/硬件下采样滤波），yuv2rgb_mode=0（无色域转换），rotate_mode=0
    PutU8(req, 0xba, 1);
    PutU8(req, 0xfa, 0);
    PutU8(req, 0xfc, 0);
    // MMU 使能基址
    PutU8(req, 0x100, 1);
  }

  int BlitFdToVa(int src_fd, int sw, int sh, int svw, int svh,
                 uint8_t *dst_y, int dw, int dh, int dvw, int dvh) const {
    RawReq req;
    FillCommon(req, sw, sh, svw, svh, dst_y, dw, dh, dvw, dvh);
    PutU64(req, 0x08, static_cast<uint64_t>(src_fd));
    PutU64(req, 0x10, 0);
    PutU64(req, 0x18, static_cast<uint64_t>(svw) * svh);
    // DRM/IOMMU dma-buf 为非连续页表，与用户态 VA 一样需开启 src_mmu=1 与 dst_mmu=1
    PutU32(req, 0x110, 0x80000521u);
    return IoctlRetry(kIoctlBlitSync, &req);
  }

  int BlitVaToVa(const uint8_t *src_y, int sw, int sh, int svw, int svh,
                 uint8_t *dst_y, int dw, int dh, int dvw, int dvh) const {
    RawReq req;
    FillCommon(req, sw, sh, svw, svh, dst_y, dw, dh, dvw, dvh);
    const uint64_t src_y_va = reinterpret_cast<uint64_t>(src_y);
    const uint64_t src_uv_va = src_y_va + static_cast<uint64_t>(svw) * svh;
    PutU64(req, 0x08, 0);
    PutU64(req, 0x10, src_y_va);
    PutU64(req, 0x18, src_uv_va);
    // src 与 dst 均为用户态 VA（src_mmu=1, dst_mmu=1）
    PutU32(req, 0x110, 0x80000521u);
    return IoctlRetry(kIoctlBlitSync, &req);
  }

  static bool EnsureBuffer(uint8_t *&buf, size_t &cap, size_t need) {
    if (buf && cap >= need)
      return true;
    FreeBuffer(buf, cap);
    const size_t alloc_size = (need + 4095) & ~size_t(4095);
    void *ptr = nullptr;
    if (posix_memalign(&ptr, 4096, alloc_size) != 0 || !ptr)
      return false;
    buf = static_cast<uint8_t *>(ptr);
    cap = alloc_size;
    return true;
  }

  static void FreeBuffer(uint8_t *&buf, size_t &cap) {
    if (buf) {
      std::free(buf);
      buf = nullptr;
    }
    cap = 0;
  }

  bool Init() {
#if !defined(__aarch64__)
    return false;
#else
    const char *env = std::getenv("FFPLAYER_RGA");
    if (env && std::strcmp(env, "0") == 0) {
      LOG(INFO) << "RGA2 pre-scaling disabled by FFPLAYER_RGA=0";
      return false;
    }
    fd_ = open("/dev/rga", O_RDWR | O_CLOEXEC);
    if (fd_ < 0)
      return false;
    char ver[32] = {};
    if (IoctlRetry(kIoctlGetVersion, ver) < 0) {
      Close();
      return false;
    }
    ver[sizeof(ver) - 1] = '\0';
    const double ver_num = std::strtod(ver, nullptr);
    if (ver_num < 3.0) {
      LOG(INFO) << "RGA version " << ver << " < 3.0, hardware pre-scaling skipped";
      Close();
      return false;
    }
    LOG(INFO) << "RGA2 hardware pre-scaling enabled (ver=" << ver << ")";
    return true;
#endif
  }

  void Close() {
    if (fd_ >= 0) {
      close(fd_);
      fd_ = -1;
    }
  }

  State state_ = State::Unknown;
  int fd_ = -1;
  int failures_ = 0;
  uint8_t *dst_buf_ = nullptr;
  size_t dst_cap_ = 0;
  uint8_t *mid_buf_ = nullptr;
  size_t mid_cap_ = 0;
};

} // namespace render
} // namespace ffmpeg_player

#endif
