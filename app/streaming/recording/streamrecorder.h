#pragma once

#include <SDL.h>
#include <QDir>
#include <QDateTime>
#include <QProcess>
#include <cstdio>

class StreamRecorder
{
public:
    StreamRecorder();
    ~StreamRecorder();

    bool startRecording(int videoFormat, int width, int height, int fps,
                        int sampleRate, int channelCount, int sampleSize, bool isFloatAudio);
    void stopRecording();

    void writeVideoData(const char* data, int size, bool isKeyframe);
    void writeAudioData(const void* data, int sizeBytes);

    bool isRecording() const {
        return SDL_AtomicGet(const_cast<SDL_atomic_t*>(&m_IsRecording)) != 0;
    }

    QString getRecordingPath() const { return m_OutputDir; }

private:
    void finalizeWavHeader();
    void muxToMkv();

    SDL_atomic_t m_IsRecording;
    SDL_mutex* m_Mutex;

    FILE* m_VideoFile;
    FILE* m_AudioFile;

    QString m_OutputDir;
    QString m_VideoFilePath;
    QString m_AudioFilePath;
    QString m_MkvFilePath;

    int m_VideoFormat;
    int m_Width;
    int m_Height;
    int m_Fps;
    int m_SampleRate;
    int m_ChannelCount;
    int m_SampleSize;
    bool m_IsFloatAudio;

    bool m_GotFirstKeyframe;
    uint32_t m_AudioDataSize;
    uint32_t m_FramesSinceLastKeyframe;
    uint32_t m_KeyframeInterval;
    uint64_t m_VideoDataSize;
    Uint32 m_RecordingStartTicks;
    uint32_t m_FrameCount;
};
