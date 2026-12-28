#pragma once

#include "FFmpegCore.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iomanip>
#include <locale>
#include <sstream>
#include <vector>

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace ffmpeg_player {

// 1.0x 原速走轻量 SwrContext 直通（跳过 AVFilterGraph / atempo WSOLA / 每帧字典解析），
// 倍速时无缝切换至 atempo + aformat，切回 1.0x 后排空回到直通，保持音调与精准源时间轴。
class AudioTempo {
  AVFilterGraph *graph_ = nullptr;
  AVFilterContext *source_ = nullptr;
  AVFilterContext *tempo_ = nullptr;
  AVFilterContext *sink_ = nullptr;
  SwrContext *swr_ = nullptr;
  AVFrame *out_frame_ = nullptr;
  std::vector<uint8_t> pcm_buf_;

  int in_rate_ = 0;
  AVChannelLayout in_ch_layout_{};
  AVSampleFormat in_fmt_ = AV_SAMPLE_FMT_NONE;
  int out_rate_ = 0;
  int out_channels_ = 0;
  AVChannelLayout out_ch_layout_{};

  bool initialized_ = false;
  bool bypass_ = false;
  bool switch_pending_ = false;
  double rate_ = 1.0;
  double pending_rate_ = 1.0;
  double input_source_seconds_ = 0.0;
  double graph_source_offset_ = 0.0;
  double output_source_end_ = NAN;

  static bool IsUnityRate(double r) { return std::abs(r - 1.0) < 1e-6; }

  static bool FrameChannelLayout(const AVFrame *frame, AVChannelLayout *out) {
    av_channel_layout_uninit(out);
    if (!frame || frame->ch_layout.nb_channels <= 0)
      return false;
    if (frame->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC)
      return av_channel_layout_copy(out, &frame->ch_layout) >= 0;
    av_channel_layout_default(out, frame->ch_layout.nb_channels);
    return out->nb_channels > 0;
  }

  void FreeGraph() {
    avfilter_graph_free(&graph_);
    source_ = tempo_ = sink_ = nullptr;
  }

  void FreeSwr() {
    if (swr_)
      swr_free(&swr_);
  }

  bool InitSwr() {
    FreeSwr();
    if (swr_alloc_set_opts2(&swr_, &out_ch_layout_, AV_SAMPLE_FMT_S16, out_rate_,
                            &in_ch_layout_, in_fmt_, in_rate_, 0, nullptr) < 0 || !swr_) {
      FreeSwr();
      return false;
    }
    av_opt_set_int(swr_, "filter_size", 16, 0);
    av_opt_set_int(swr_, "linear_interp", 1, 0);
    if (swr_init(swr_) < 0) {
      FreeSwr();
      return false;
    }
    return true;
  }

  static std::string FormatFilterDouble(double value) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::fixed << std::setprecision(6) << value;
    return oss.str();
  }

  bool InitGraph(double rate) {
    FreeGraph();
    graph_ = avfilter_graph_alloc();
    if (!graph_)
      return false;
    graph_->nb_threads = 1;
    const char *format = av_get_sample_fmt_name(in_fmt_);
    char in_layout_str[64] = {};
    char out_layout_str[64] = {};
    const int in_desc = av_channel_layout_describe(&in_ch_layout_, in_layout_str, sizeof(in_layout_str));
    const int out_desc = av_channel_layout_describe(&out_ch_layout_, out_layout_str, sizeof(out_layout_str));
    if (!format || in_rate_ <= 0 || in_ch_layout_.nb_channels <= 0 ||
        in_desc < 0 || in_desc >= static_cast<int>(sizeof(in_layout_str)) ||
        out_desc < 0 || out_desc >= static_cast<int>(sizeof(out_layout_str))) {
      FreeGraph();
      return false;
    }
    std::ostringstream input;
    input.imbue(std::locale::classic());
    input << "time_base=1/" << in_rate_ << ":sample_rate=" << in_rate_
          << ":sample_fmt=" << format << ":channel_layout=" << in_layout_str;
    AVFilterContext *convert = nullptr;
    const std::string tempo_args = "tempo=" + FormatFilterDouble(rate) + ":source_timestamps=1";
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << "sample_fmts=s16:sample_rates=" << out_rate_
           << ":channel_layouts=" << out_layout_str;
    if (avfilter_graph_create_filter(&source_, avfilter_get_by_name("abuffer"), "input",
                                     input.str().c_str(), nullptr, graph_) < 0 ||
        avfilter_graph_create_filter(&tempo_, avfilter_get_by_name("atempo"), "tempo",
                                     tempo_args.c_str(), nullptr, graph_) < 0 ||
        avfilter_graph_create_filter(&convert, avfilter_get_by_name("aformat"), "format",
                                     output.str().c_str(), nullptr, graph_) < 0 ||
        avfilter_graph_create_filter(&sink_, avfilter_get_by_name("abuffersink"), "output",
                                     nullptr, nullptr, graph_) < 0 ||
        avfilter_link(source_, 0, tempo_, 0) < 0 ||
        avfilter_link(tempo_, 0, convert, 0) < 0 ||
        avfilter_link(convert, 0, sink_, 0) < 0 ||
        avfilter_graph_config(graph_, nullptr) < 0) {
      FreeGraph();
      return false;
    }
    return true;
  }

  int EmitSwrSamples(int converted, const std::function<bool(AVFrame *)> &consume, bool &keep) {
    keep = true;
    if (converted <= 0)
      return 0;
    av_frame_unref(out_frame_);
    out_frame_->data[0] = pcm_buf_.data();
    out_frame_->extended_data = out_frame_->data;
    out_frame_->nb_samples = converted;
    out_frame_->sample_rate = out_rate_;
    av_channel_layout_copy(&out_frame_->ch_layout, &out_ch_layout_);
    out_frame_->format = AV_SAMPLE_FMT_S16;
    keep = consume(out_frame_);
    out_frame_->data[0] = nullptr;
    out_frame_->nb_samples = 0;
    av_channel_layout_uninit(&out_frame_->ch_layout);
    return 0;
  }

  int FlushSwr(const std::function<bool(AVFrame *)> &consume, bool &keep) {
    keep = true;
    if (!swr_)
      return 0;
    const int64_t delay = swr_get_delay(swr_, in_rate_);
    if (delay <= 0)
      return 0;
    const int out_cap = static_cast<int>(
        av_rescale_rnd(delay, out_rate_, in_rate_, AV_ROUND_UP)) + 32;
    const size_t need = static_cast<size_t>(out_cap) * out_channels_ * 2;
    if (pcm_buf_.size() < need)
      pcm_buf_.resize(need);
    uint8_t *out_planes[1] = {pcm_buf_.data()};
    const int converted = swr_convert(swr_, out_planes, out_cap, nullptr, 0);
    if (converted < 0)
      return converted;
    output_source_end_ = input_source_seconds_;
    return EmitSwrSamples(converted, consume, keep);
  }

  int DrainGraphFrames(const std::function<bool(AVFrame *)> &consume, bool &keep) {
    keep = true;
    int ret = 0;
    while ((ret = av_buffersink_get_frame(sink_, out_frame_)) >= 0) {
      const auto *position = av_dict_get(out_frame_->metadata, "lavfi.atempo.source_end_us", nullptr, 0);
      if (position) {
        output_source_end_ = graph_source_offset_ +
            std::strtoll(position->value, nullptr, 10) / static_cast<double>(AV_TIME_BASE);
      } else if (std::isfinite(output_source_end_)) {
        // The resampler's final fractional-sample drain has no input props.
        output_source_end_ += static_cast<double>(out_frame_->nb_samples) / out_frame_->sample_rate * rate_;
      } else {
        av_frame_unref(out_frame_);
        return AVERROR_INVALIDDATA;
      }
      keep = consume(out_frame_);
      av_frame_unref(out_frame_);
      if (!keep)
        break;
    }
    return ret == AVERROR(EAGAIN) || ret == AVERROR_EOF ? 0 : ret;
  }

public:
  AudioTempo() = default;
  AudioTempo(const AudioTempo &) = delete;
  AudioTempo &operator=(const AudioTempo &) = delete;
  ~AudioTempo() {
    Reset();
    av_frame_free(&out_frame_);
  }

  void Reset() {
    FreeGraph();
    FreeSwr();
    av_channel_layout_uninit(&in_ch_layout_);
    av_channel_layout_uninit(&out_ch_layout_);
    if (out_frame_)
      av_frame_unref(out_frame_);
    initialized_ = false;
    bypass_ = false;
    switch_pending_ = false;
    input_source_seconds_ = 0.0;
    graph_source_offset_ = 0.0;
    output_source_end_ = NAN;
  }

  bool Init(const AVFrame *frame, int sample_rate, int channels, double rate) {
    Reset();
    FFmpegCore::Init();
    if (!frame || frame->sample_rate <= 0 || frame->ch_layout.nb_channels <= 0 ||
        sample_rate <= 0 || channels <= 0 || !std::isfinite(rate) || rate < 0.5 || rate > 2.0)
      return false;
    if (!FrameChannelLayout(frame, &in_ch_layout_))
      return false;
    av_channel_layout_default(&out_ch_layout_, channels);
    if (out_ch_layout_.nb_channels <= 0) {
      Reset();
      return false;
    }
    if (!out_frame_) {
      out_frame_ = av_frame_alloc();
      if (!out_frame_) {
        Reset();
        return false;
      }
    }
    in_rate_ = frame->sample_rate;
    in_fmt_ = static_cast<AVSampleFormat>(frame->format);
    out_rate_ = sample_rate;
    out_channels_ = channels;
    rate_ = pending_rate_ = rate;

    if (IsUnityRate(rate)) {
      if (!InitSwr()) {
        Reset();
        return false;
      }
      bypass_ = true;
    } else {
      if (!InitGraph(rate)) {
        Reset();
        return false;
      }
      bypass_ = false;
    }
    initialized_ = true;
    return true;
  }

  // 与 Process 在同一音频线程调用，保留 atempo 的重叠窗口和已缓存的样本。
  int SetRate(double rate) {
    if (!initialized_ || !std::isfinite(rate) || rate < 0.5 || rate > 2.0)
      return AVERROR(EINVAL);
    if (bypass_) {
      pending_rate_ = rate;
      if (IsUnityRate(rate)) {
        switch_pending_ = false;
        rate_ = 1.0;
      } else {
        switch_pending_ = true;
      }
      return 0;
    }
    if (IsUnityRate(rate)) {
      pending_rate_ = 1.0;
      switch_pending_ = true;
      return 0;
    }
    pending_rate_ = rate;
    switch_pending_ = false;
    const std::string rate_str = FormatFilterDouble(rate);
    const int ret = avfilter_process_command(tempo_, "tempo", rate_str.c_str(),
                                             nullptr, 0, 0);
    if (ret >= 0)
      rate_ = rate;
    return ret;
  }

  // Valid inside the consume callback. The filter owns the tempo-change origin.
  double OutputSourceEnd() const { return output_source_end_; }

  int Process(AVFrame *frame, const std::function<bool(AVFrame *)> &consume) {
    if (!initialized_)
      return AVERROR(EINVAL);

    const bool switching_to_graph = switch_pending_ && frame && bypass_ && !IsUnityRate(pending_rate_);

    // bypass 模式下先检查本帧输入格式变化，确保切往 graph 前输入元数据也保持最新。
    if (bypass_ && frame) {
      AVChannelLayout layout{};
      if (!FrameChannelLayout(frame, &layout))
        return AVERROR(EINVAL);
      if (frame->sample_rate != in_rate_ || frame->format != in_fmt_ ||
          av_channel_layout_compare(&layout, &in_ch_layout_) != 0) {
        bool keep = true;
        const int fret = FlushSwr(consume, keep);
        if (fret < 0 || !keep) {
          av_channel_layout_uninit(&layout);
          return fret;
        }
        in_rate_ = frame->sample_rate;
        in_fmt_ = static_cast<AVSampleFormat>(frame->format);
        av_channel_layout_uninit(&in_ch_layout_);
        const int copy_ret = av_channel_layout_copy(&in_ch_layout_, &layout);
        av_channel_layout_uninit(&layout);
        if (copy_ret < 0) {
          Reset();
          return AVERROR(ENOMEM);
        }
        if (!switching_to_graph && !InitSwr()) {
          Reset();
          return AVERROR(ENOMEM);
        }
      } else {
        av_channel_layout_uninit(&layout);
      }
    }

    if (switch_pending_ && frame) {
      bool keep = true;
      if (bypass_ && !IsUnityRate(pending_rate_)) {
        const int fret = FlushSwr(consume, keep);
        if (fret < 0 || !keep)
          return fret;
        switch_pending_ = false;
        FreeSwr();
        graph_source_offset_ = input_source_seconds_;
        if (!InitGraph(pending_rate_)) {
          Reset();
          return AVERROR(ENOMEM);
        }
        bypass_ = false;
        rate_ = pending_rate_;
      } else if (!bypass_ && IsUnityRate(pending_rate_)) {
        if (!source_ || !sink_) {
          Reset();
          return AVERROR(EINVAL);
        }
        int fret = av_buffersrc_add_frame_flags(source_, nullptr, AV_BUFFERSRC_FLAG_KEEP_REF);
        if (fret < 0)
          return fret;
        fret = DrainGraphFrames(consume, keep);
        if (fret < 0 || !keep)
          return fret;
        switch_pending_ = false;
        FreeGraph();
        AVChannelLayout layout{};
        if (!FrameChannelLayout(frame, &layout)) {
          Reset();
          return AVERROR(EINVAL);
        }
        in_rate_ = frame->sample_rate;
        in_fmt_ = static_cast<AVSampleFormat>(frame->format);
        av_channel_layout_uninit(&in_ch_layout_);
        const int copy_ret = av_channel_layout_copy(&in_ch_layout_, &layout);
        av_channel_layout_uninit(&layout);
        if (copy_ret < 0 || !InitSwr()) {
          Reset();
          return AVERROR(ENOMEM);
        }
        bypass_ = true;
        rate_ = 1.0;
      } else {
        switch_pending_ = false;
      }
    }

    if (bypass_) {
      bool keep = true;
      if (!frame)
        return FlushSwr(consume, keep);
      if (!swr_)
        return AVERROR(EINVAL);
      // 输入本身已是目标 S16 / 采样率 / 声道且无重采样残留：零拷贝直通。
      if (in_fmt_ == AV_SAMPLE_FMT_S16 && in_rate_ == out_rate_ &&
          av_channel_layout_compare(&in_ch_layout_, &out_ch_layout_) == 0 &&
          swr_get_delay(swr_, in_rate_) == 0) {
        input_source_seconds_ += static_cast<double>(frame->nb_samples) / frame->sample_rate;
        output_source_end_ = input_source_seconds_;
        consume(frame);
        return 0;
      }
      const int64_t delay = swr_get_delay(swr_, in_rate_);
      const int out_cap = static_cast<int>(
          av_rescale_rnd(delay + frame->nb_samples, out_rate_, in_rate_, AV_ROUND_UP)) + 16;
      const size_t need = static_cast<size_t>(out_cap) * out_channels_ * 2;
      if (pcm_buf_.size() < need)
        pcm_buf_.resize(need);
      uint8_t *out_planes[1] = {pcm_buf_.data()};
      const int converted = swr_convert(swr_, out_planes, out_cap,
                                        const_cast<const uint8_t **>(frame->extended_data),
                                        frame->nb_samples);
      if (converted < 0)
        return converted;
      input_source_seconds_ += static_cast<double>(frame->nb_samples) / frame->sample_rate;
      const double remaining_src = static_cast<double>(swr_get_delay(swr_, in_rate_)) / in_rate_;
      output_source_end_ = std::max(0.0, input_source_seconds_ - remaining_src);
      return EmitSwrSamples(converted, consume, keep);
    }

    if (!source_ || !sink_)
      return AVERROR(EINVAL);
    if (frame)
      input_source_seconds_ += static_cast<double>(frame->nb_samples) / frame->sample_rate;
    const int ret = av_buffersrc_add_frame_flags(source_, frame, AV_BUFFERSRC_FLAG_KEEP_REF);
    if (ret < 0)
      return ret;
    bool keep = true;
    return DrainGraphFrames(consume, keep);
  }
};
} // namespace ffmpeg_player
