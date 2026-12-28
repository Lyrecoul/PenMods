// Link against the player's patched ARM64 FFmpeg. The fixtures and runner
// are in test_ffmpeg_seek_patch.py. No Qt, audio output or decoder is needed.
#include "Demuxer.hpp"
#include "PacketCache.hpp"

#include <cstdio>
#include <cstdlib>
#include <malloc.h>

using namespace ffmpeg_player;

static void check(bool ok, const char *message) {
  if (!ok) {
    std::fprintf(stderr, "FAILED %s\n", message);
    std::exit(1);
  }
}

static int heapBytes() {
  // Newer Zig headers deprecate mallinfo, but mallinfo2 requires glibc 2.33.
  // The RK3326 ships 2.27 and this standalone probe measures only a 1 MiB cache.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
  return mallinfo().uordblks;
#pragma GCC diagnostic pop
}

static void checkSeek(const std::string &path, bool audioOnly) {
  Demuxer input;
  check(input.Open(path), "open seek fixture");
  AVPacket *packet = av_packet_alloc();
  check(packet, "allocate test packet");
  // First interrupt a partial read, then seek repeatedly after draining to EOF.
  for (int i = 0; i < 10; ++i) {
    check(input.ReadPacket(packet) >= 0, "initial packets");
    av_packet_unref(packet);
  }
  for (int ms : {3250, 1300, 4100, 0, 2270, 1777}) {
    check(input.Seek(ms * 1000LL) >= 0, "seek");
    int audio = 0, video = 0;
    double first = -1, end = -1;
    int ret;
    while ((ret = input.ReadPacket(packet)) >= 0) {
      const int idx = packet->stream_index;
      const bool isVideo = idx == input.GetVideoStreamIndex();
      const bool isAudio = idx == input.GetAudioStreamIndex();
      if ((audioOnly && isAudio) || isVideo) {
        const double unit = av_q2d(input.GetRawContext()->streams[idx]->time_base);
        if (!(isVideo ? video : audio)) {
          check(!isVideo || (packet->flags & AV_PKT_FLAG_KEY), "missing decode prefix");
          first = packet->pts * unit;
        }
        end = std::max(end, (packet->pts + packet->duration) * unit);
      }
      audio += isAudio;
      video += isVideo;
      av_packet_unref(packet);
    }
    std::printf("%s %dms audio=%d video=%d %.3f..%.3f\n",
                path.c_str(), ms, audio, video, first, end);
    check(ret == AVERROR_EOF && audio && (audioOnly || video), "no packets after seek");
    check(first <= ms * .001 + .05 && first >= ms * .001 - 1.1 && end >= 4.9,
          "wrong seek range");
  }
  av_packet_free(&packet);
}

static void checkCache() {
  PacketCache cache;
  PacketCache::Config config;
  config.forward = 1 << 20;
  config.backward = 0;
  cache.Open(config, true, false, true, 1);
  AVPacket *packet = av_packet_alloc();
  check(packet, "allocate cache packet");
  // The player targets glibc 2.27. Measure allocator usage in this single
  // threaded process, excluding the input packet retained by the producer.
  const int baseline = heapBytes();
  auto push = [&](int size, int i) {
    check(av_new_packet(packet, size) == 0, "allocate payload");
    packet->pts = packet->dts = i + 30;
    packet->duration = 1;
    return cache.Push(packet, true, AVRational{1, 30}, 1. / 30);
  };
  int count = 0;
  while (cache.WantRead() && push(256, count)) ++count;
  av_packet_unref(packet);
  const auto full = cache.Get(0);
  const int allocated = heapBytes() - baseline;
  check(count > 128 && allocated > 0 && allocated <= full.bytes &&
        full.bytes <= config.forward, "missing ARM64 packet allocation in budget");
  int serial = 0;
  while (!cache.Empty(true)) {
    AVPacket *out = nullptr;
    check(cache.Pop(true, out, serial, [] { return false; }), "pop");
    av_packet_free(&out);
  }
  const auto idle = cache.Get(0);
  check(idle.bytes >= 128 * static_cast<int64_t>(sizeof(AVPacket)) &&
        idle.bytes >= heapBytes() - baseline, "missing pooled nodes");
  check(push(config.forward - 1024, count), "spare nodes blocked admission");
  const auto large = cache.Get(0);
  check(!large.transientBytes && large.bytes <= config.forward, "pool overflow");
  std::printf("cache packets=%d heap=%d full=%lld idle=%lld large=%lld\n", count, allocated,
              (long long)full.bytes, (long long)idle.bytes, (long long)large.bytes);
  cache.Clear();
  check(cache.Get(0).bytes == 0, "cache did not clear");
  av_packet_free(&packet);
}

int main(int argc, char **argv) {
  check(argc >= 2, "expected fixture directory");
  checkCache();
  const std::string base = std::string(argv[1]) + "/";
  for (const std::string &prefix : {std::string(), std::string("file:")}) {
    Demuxer input;
    check(input.Open(prefix + base + "delayed.mp4"), "open offset MP4");
    check(input.GetRawContext()->duration == 7 * AV_TIME_BASE, "offset MP4 duration");
  }
  checkSeek(base + "audio.flac", true);
  for (const char *name : {"ts/video.m3u8", "mp4/video.m3u8"}) {
    checkSeek(base + name, false);
    if (argc > 2) checkSeek(std::string(argv[2]) + "/" + name, false);
  }
}
