// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "tweaker/AsrWav.h"

#include <QtEndian>

#include <cstring>

namespace mod::asr {

namespace {

void writeU16(char* out, quint16 value) { qToLittleEndian<quint16>(value, reinterpret_cast<uchar*>(out)); }
void writeU32(char* out, quint32 value) { qToLittleEndian<quint32>(value, reinterpret_cast<uchar*>(out)); }

} // namespace

QByteArray extractChannel(const QByteArray& interleaved, int channels, int channel) {
    if (channels <= 1 || channel < 0 || channel >= channels) {
        QByteArray mono = interleaved;
        if (mono.size() & 1) mono.chop(1); // 丢掉可能被截断的半个采样
        return mono;
    }

    const int  frameBytes = channels * 2;
    const int  frames     = static_cast<int>(interleaved.size() / frameBytes);
    QByteArray mono;
    mono.resize(frames * 2);
    const char* source = interleaved.constData();
    char*       target = mono.data();
    for (int frame = 0; frame < frames; ++frame) {
        const int offset      = frame * frameBytes + channel * 2;
        target[frame * 2]     = source[offset];
        target[frame * 2 + 1] = source[offset + 1];
    }
    return mono;
}

void writeWavHeader(char out[44], quint32 pcmBytes, int sampleRate, int channels, int bitsPerSample) {
    const int blockAlign = channels * (bitsPerSample / 8);
    std::memcpy(out + 0, "RIFF", 4);
    writeU32(out + 4, static_cast<quint32>(36 + pcmBytes));
    std::memcpy(out + 8, "WAVE", 4);
    std::memcpy(out + 12, "fmt ", 4);
    writeU32(out + 16, 16);
    writeU16(out + 20, 1);
    writeU16(out + 22, static_cast<quint16>(channels));
    writeU32(out + 24, static_cast<quint32>(sampleRate));
    writeU32(out + 28, static_cast<quint32>(sampleRate * blockAlign));
    writeU16(out + 32, static_cast<quint16>(blockAlign));
    writeU16(out + 34, static_cast<quint16>(bitsPerSample));
    std::memcpy(out + 36, "data", 4);
    writeU32(out + 40, pcmBytes);
}

QByteArray buildWav(const QByteArray& pcm, int sampleRate, int channels, int bitsPerSample) {
    QByteArray out;
    out.resize(44);
    out.reserve(44 + pcm.size());
    writeWavHeader(out.data(), static_cast<quint32>(pcm.size()), sampleRate, channels, bitsPerSample);
    out.append(pcm);
    return out;
}

} // namespace mod::asr
