#include "streamrecorder.h"
#include "../session.h"

#include <Limelight.h>
#include <QStandardPaths>

StreamRecorder::StreamRecorder()
    : m_Mutex(SDL_CreateMutex()),
      m_VideoFile(nullptr),
      m_AudioFile(nullptr),
      m_VideoFormat(0),
      m_Width(0),
      m_Height(0),
      m_Fps(0),
      m_SampleRate(0),
      m_ChannelCount(0),
      m_SampleSize(0),
      m_IsFloatAudio(false),
      m_GotFirstKeyframe(false),
      m_AudioDataSize(0),
      m_FramesSinceLastKeyframe(0),
      m_KeyframeInterval(0),
      m_VideoDataSize(0),
      m_RecordingStartTicks(0),
      m_FrameCount(0)
{
    SDL_AtomicSet(&m_IsRecording, 0);
}

StreamRecorder::~StreamRecorder()
{
    if (isRecording()) {
        stopRecording();
    }
    SDL_DestroyMutex(m_Mutex);
}

bool StreamRecorder::startRecording(int videoFormat, int width, int height, int fps,
                                    int sampleRate, int channelCount, int sampleSize, bool isFloatAudio)
{
    SDL_LockMutex(m_Mutex);

    if (SDL_AtomicGet(&m_IsRecording)) {
        SDL_UnlockMutex(m_Mutex);
        return false;
    }

    // Create output directory
    QString moviesDir = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    m_OutputDir = moviesDir + "/Moonlight Recordings";
    QDir().mkpath(m_OutputDir);

    QString timestamp = QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss");
    QString baseName = m_OutputDir + "/moonlight_" + timestamp;

    // Determine video file extension
    QString videoExt;
    if (videoFormat & (VIDEO_FORMAT_H265 | VIDEO_FORMAT_H265_MAIN10 |
                       VIDEO_FORMAT_H265_REXT8_444 | VIDEO_FORMAT_H265_REXT10_444)) {
        videoExt = ".h265";
    } else if (videoFormat & (VIDEO_FORMAT_AV1_MAIN8 | VIDEO_FORMAT_AV1_MAIN10 |
                              VIDEO_FORMAT_AV1_HIGH8_444 | VIDEO_FORMAT_AV1_HIGH10_444)) {
        videoExt = ".av1";
    } else {
        videoExt = ".h264";
    }

    m_VideoFilePath = baseName + videoExt;
    m_AudioFilePath = baseName + ".wav";
    m_MkvFilePath = baseName + ".mkv";

    // Open video file
    m_VideoFile = fopen(m_VideoFilePath.toUtf8().constData(), "wb");
    if (!m_VideoFile) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "StreamRecorder: Failed to open video file: %s",
                     m_VideoFilePath.toUtf8().constData());
        SDL_UnlockMutex(m_Mutex);
        return false;
    }

    // Open audio file and write WAV header placeholder
    m_AudioFile = fopen(m_AudioFilePath.toUtf8().constData(), "wb");
    if (!m_AudioFile) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "StreamRecorder: Failed to open audio file: %s",
                     m_AudioFilePath.toUtf8().constData());
        fclose(m_VideoFile);
        m_VideoFile = nullptr;
        SDL_UnlockMutex(m_Mutex);
        return false;
    }

    m_VideoFormat = videoFormat;
    m_Width = width;
    m_Height = height;
    m_Fps = fps;
    m_SampleRate = sampleRate;
    m_ChannelCount = channelCount;
    m_SampleSize = sampleSize;
    m_IsFloatAudio = isFloatAudio;
    m_GotFirstKeyframe = false;
    m_AudioDataSize = 0;
    m_FramesSinceLastKeyframe = 0;
    m_KeyframeInterval = fps * 2; // Request IDR every 2 seconds
    m_VideoDataSize = 0;
    m_RecordingStartTicks = SDL_GetTicks();
    m_FrameCount = 0;

    // Write WAV header placeholder (44 bytes, will be finalized on stop)
    uint16_t audioFormat = isFloatAudio ? 3 : 1; // 3 = IEEE float, 1 = PCM
    int byteRate = sampleRate * channelCount * sampleSize;
    int blockAlign = channelCount * sampleSize;

    // RIFF header
    fwrite("RIFF", 1, 4, m_AudioFile);
    uint32_t placeholder = 0;
    fwrite(&placeholder, 4, 1, m_AudioFile); // ChunkSize (placeholder)
    fwrite("WAVE", 1, 4, m_AudioFile);

    // fmt subchunk
    fwrite("fmt ", 1, 4, m_AudioFile);
    uint32_t fmtSize = 16;
    fwrite(&fmtSize, 4, 1, m_AudioFile);
    fwrite(&audioFormat, 2, 1, m_AudioFile);
    uint16_t channels16 = (uint16_t)channelCount;
    fwrite(&channels16, 2, 1, m_AudioFile);
    uint32_t sampleRate32 = (uint32_t)sampleRate;
    fwrite(&sampleRate32, 4, 1, m_AudioFile);
    uint32_t byteRate32 = (uint32_t)byteRate;
    fwrite(&byteRate32, 4, 1, m_AudioFile);
    uint16_t blockAlign16 = (uint16_t)blockAlign;
    fwrite(&blockAlign16, 2, 1, m_AudioFile);
    uint16_t bitsPerSample = (uint16_t)(sampleSize * 8);
    fwrite(&bitsPerSample, 2, 1, m_AudioFile);

    // data subchunk
    fwrite("data", 1, 4, m_AudioFile);
    fwrite(&placeholder, 4, 1, m_AudioFile); // DataSize (placeholder)

    SDL_AtomicSet(&m_IsRecording, 1);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "StreamRecorder: Recording started - %s",
                baseName.toUtf8().constData());

    SDL_UnlockMutex(m_Mutex);
    return true;
}

void StreamRecorder::stopRecording()
{
    SDL_LockMutex(m_Mutex);

    if (!SDL_AtomicGet(&m_IsRecording)) {
        SDL_UnlockMutex(m_Mutex);
        return;
    }

    SDL_AtomicSet(&m_IsRecording, 0);

    if (m_VideoFile) {
        fclose(m_VideoFile);
        m_VideoFile = nullptr;
    }

    if (m_AudioFile) {
        finalizeWavHeader();
        fclose(m_AudioFile);
        m_AudioFile = nullptr;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "StreamRecorder: Recording stopped. Video: %s, Audio: %s",
                m_VideoFilePath.toUtf8().constData(),
                m_AudioFilePath.toUtf8().constData());

    // Clear the recording overlay
    Session* session = Session::get();
    if (session) {
        session->getOverlayManager().setOverlayState(Overlay::OverlayStatusUpdate, false);
    }

    SDL_UnlockMutex(m_Mutex);

    // Mux in a separate step (outside the lock)
    muxToMkv();
}

void StreamRecorder::writeVideoData(const char* data, int size, bool isKeyframe)
{
    if (!SDL_AtomicGet(&m_IsRecording)) {
        return;
    }

    SDL_LockMutex(m_Mutex);

    if (!m_VideoFile) {
        SDL_UnlockMutex(m_Mutex);
        return;
    }

    // Skip frames until we get the first keyframe
    if (!m_GotFirstKeyframe) {
        if (!isKeyframe) {
            SDL_UnlockMutex(m_Mutex);
            return;
        }
        m_GotFirstKeyframe = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "StreamRecorder: Got first keyframe, video recording active");
    }

    if (isKeyframe) {
        m_FramesSinceLastKeyframe = 0;
    } else {
        m_FramesSinceLastKeyframe++;
        if (m_FramesSinceLastKeyframe >= m_KeyframeInterval) {
            LiRequestIdrFrame();
            m_FramesSinceLastKeyframe = 0;
        }
    }

    fwrite(data, 1, size, m_VideoFile);
    m_VideoDataSize += size;
    m_FrameCount++;

    // Update overlay every second
    if (m_Fps > 0 && (m_FrameCount % m_Fps) == 0) {
        Uint32 elapsedMs = SDL_GetTicks() - m_RecordingStartTicks;
        int totalSecs = elapsedMs / 1000;
        int mins = totalSecs / 60;
        int secs = totalSecs % 60;
        double totalGB = (double)(m_VideoDataSize + m_AudioDataSize) / (1024.0 * 1024.0 * 1024.0);

        char statusBuf[64];
        SDL_snprintf(statusBuf, sizeof(statusBuf), "REC %02d:%02d | %.2f GB", mins, secs, totalGB);

        Session* session = Session::get();
        if (session) {
            session->getOverlayManager().updateOverlayText(Overlay::OverlayStatusUpdate, statusBuf);
            session->getOverlayManager().setOverlayState(Overlay::OverlayStatusUpdate, true);
        }
    }

    SDL_UnlockMutex(m_Mutex);
}

void StreamRecorder::writeAudioData(const void* data, int sizeBytes)
{
    if (!SDL_AtomicGet(&m_IsRecording)) {
        return;
    }

    SDL_LockMutex(m_Mutex);

    if (!m_AudioFile) {
        SDL_UnlockMutex(m_Mutex);
        return;
    }

    fwrite(data, 1, sizeBytes, m_AudioFile);
    m_AudioDataSize += sizeBytes;

    SDL_UnlockMutex(m_Mutex);
}

void StreamRecorder::finalizeWavHeader()
{
    // Must be called with m_Mutex held and m_AudioFile open
    if (!m_AudioFile) {
        return;
    }

    // Update RIFF ChunkSize (file size - 8)
    uint32_t riffSize = 36 + m_AudioDataSize;
    fseek(m_AudioFile, 4, SEEK_SET);
    fwrite(&riffSize, 4, 1, m_AudioFile);

    // Update data SubchunkSize
    fseek(m_AudioFile, 40, SEEK_SET);
    fwrite(&m_AudioDataSize, 4, 1, m_AudioFile);
}

void StreamRecorder::muxToMkv()
{
    // Check if ffmpeg CLI is available
    QString ffmpegPath = "ffmpeg";

    QProcess checkProcess;
    checkProcess.start(ffmpegPath, QStringList() << "-version");
    checkProcess.waitForFinished(3000);

    if (checkProcess.exitCode() != 0 && checkProcess.error() != QProcess::UnknownError) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "StreamRecorder: ffmpeg not found, raw files left at: %s",
                    m_OutputDir.toUtf8().constData());
        return;
    }

    // Determine input codec for ffmpeg
    QString inputVideoArg;
    if (m_VideoFilePath.endsWith(".h265")) {
        inputVideoArg = "hevc";
    } else if (m_VideoFilePath.endsWith(".av1")) {
        inputVideoArg = "av1";
    } else {
        inputVideoArg = "h264";
    }

    QStringList args;
    args << "-y"
         << "-r" << QString::number(m_Fps)
         << "-f" << inputVideoArg
         << "-i" << m_VideoFilePath
         << "-i" << m_AudioFilePath
         << "-c:v" << "copy"
         << "-c:a" << "aac"
         << m_MkvFilePath;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "StreamRecorder: Muxing to %s",
                m_MkvFilePath.toUtf8().constData());

    QProcess* muxProcess = new QProcess();
    QObject::connect(muxProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                     [this, muxProcess](int exitCode, QProcess::ExitStatus) {
        if (exitCode == 0) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "StreamRecorder: Mux complete: %s",
                        m_MkvFilePath.toUtf8().constData());
        } else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "StreamRecorder: Mux failed (exit code %d). Raw files preserved.",
                         exitCode);
        }
        muxProcess->deleteLater();
    });

    muxProcess->start(ffmpegPath, args);
}
