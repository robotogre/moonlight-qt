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
    SDL_AtomicSet(&m_IsBuffering, 0);
}

StreamRecorder::~StreamRecorder()
{
    if (isRecording()) {
        stopRecording();
    }
    if (isBuffering()) {
        stopBuffering();
    }
    SDL_DestroyMutex(m_Mutex);
}

void StreamRecorder::startBuffering(int videoFormat, int width, int height, int fps,
                                     int sampleRate, int channelCount, int sampleSize, bool isFloatAudio)
{
    SDL_LockMutex(m_Mutex);

    m_VideoFormat = videoFormat;
    m_Width = width;
    m_Height = height;
    m_Fps = fps;
    m_SampleRate = sampleRate;
    m_ChannelCount = channelCount;
    m_SampleSize = sampleSize;
    m_IsFloatAudio = isFloatAudio;
    m_KeyframeInterval = fps * 2; // Request IDR every 2 seconds
    m_FramesSinceLastKeyframe = 0;
    m_GotFirstKeyframe = false;

    m_VideoBuffer.clear();
    m_AudioBuffer.clear();

    SDL_AtomicSet(&m_IsBuffering, 1);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "StreamRecorder: Replay buffer active (30s)");

    SDL_UnlockMutex(m_Mutex);
}

void StreamRecorder::stopBuffering()
{
    SDL_LockMutex(m_Mutex);

    SDL_AtomicSet(&m_IsBuffering, 0);
    m_VideoBuffer.clear();
    m_AudioBuffer.clear();

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "StreamRecorder: Replay buffer stopped");

    SDL_UnlockMutex(m_Mutex);
}

bool StreamRecorder::startRecording()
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
    if (m_VideoFormat & (VIDEO_FORMAT_H265 | VIDEO_FORMAT_H265_MAIN10 |
                       VIDEO_FORMAT_H265_REXT8_444 | VIDEO_FORMAT_H265_REXT10_444)) {
        videoExt = ".h265";
    } else if (m_VideoFormat & (VIDEO_FORMAT_AV1_MAIN8 | VIDEO_FORMAT_AV1_MAIN10 |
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

    m_AudioDataSize = 0;
    m_VideoDataSize = 0;
    m_FrameCount = 0;

    // Write WAV header placeholder (44 bytes, will be finalized on stop)
    uint16_t audioFormat = m_IsFloatAudio ? 3 : 1; // 3 = IEEE float, 1 = PCM
    int byteRate = m_SampleRate * m_ChannelCount * m_SampleSize;
    int blockAlign = m_ChannelCount * m_SampleSize;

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
    uint16_t channels16 = (uint16_t)m_ChannelCount;
    fwrite(&channels16, 2, 1, m_AudioFile);
    uint32_t sampleRate32 = (uint32_t)m_SampleRate;
    fwrite(&sampleRate32, 4, 1, m_AudioFile);
    uint32_t byteRate32 = (uint32_t)byteRate;
    fwrite(&byteRate32, 4, 1, m_AudioFile);
    uint16_t blockAlign16 = (uint16_t)blockAlign;
    fwrite(&blockAlign16, 2, 1, m_AudioFile);
    uint16_t bitsPerSample = (uint16_t)(m_SampleSize * 8);
    fwrite(&bitsPerSample, 2, 1, m_AudioFile);

    // data subchunk
    fwrite("data", 1, 4, m_AudioFile);
    fwrite(&placeholder, 4, 1, m_AudioFile); // DataSize (placeholder)

    // Flush buffered replay data to files
    flushBuffersToFiles();

    SDL_AtomicSet(&m_IsRecording, 1);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "StreamRecorder: Recording started - %s",
                baseName.toUtf8().constData());

    SDL_UnlockMutex(m_Mutex);
    return true;
}

void StreamRecorder::flushBuffersToFiles()
{
    // Must be called with m_Mutex held and files open

    // Find the oldest keyframe in the video buffer
    size_t keyframeIdx = 0;
    bool foundKeyframe = false;
    for (size_t i = 0; i < m_VideoBuffer.size(); i++) {
        if (m_VideoBuffer[i].isKeyframe) {
            keyframeIdx = i;
            foundKeyframe = true;
            break; // Take the oldest keyframe (trimBuffers already removed stale ones)
        }
    }

    if (!foundKeyframe || m_VideoBuffer.empty()) {
        // No keyframe in buffer — start fresh from live data
        m_RecordingStartTicks = SDL_GetTicks();
        m_GotFirstKeyframe = false;
        m_VideoBuffer.clear();
        m_AudioBuffer.clear();
        return;
    }

    Uint32 keyframeTimestamp = m_VideoBuffer[keyframeIdx].timestampMs;
    m_RecordingStartTicks = keyframeTimestamp;

    // Write video frames from keyframe onward
    for (size_t i = keyframeIdx; i < m_VideoBuffer.size(); i++) {
        fwrite(m_VideoBuffer[i].data.data(), 1, m_VideoBuffer[i].data.size(), m_VideoFile);
        m_VideoDataSize += m_VideoBuffer[i].data.size();
        m_FrameCount++;
    }

    // Write audio chunks from keyframe timestamp onward
    for (size_t i = 0; i < m_AudioBuffer.size(); i++) {
        if (m_AudioBuffer[i].timestampMs >= keyframeTimestamp) {
            fwrite(m_AudioBuffer[i].data.data(), 1, m_AudioBuffer[i].data.size(), m_AudioFile);
            m_AudioDataSize += m_AudioBuffer[i].data.size();
        }
    }

    m_GotFirstKeyframe = true;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "StreamRecorder: Flushed %zu video frames, buffer spanned ~%u ms",
                m_VideoBuffer.size() - keyframeIdx,
                m_VideoBuffer.back().timestampMs - keyframeTimestamp);

    m_VideoBuffer.clear();
    m_AudioBuffer.clear();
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

    // Resume buffering fresh (m_IsBuffering stays set from startBuffering)
    m_GotFirstKeyframe = false;
    m_VideoBuffer.clear();
    m_AudioBuffer.clear();

    SDL_UnlockMutex(m_Mutex);

    // Mux in a separate step (outside the lock)
    muxToMkv();
}

void StreamRecorder::trimBuffers()
{
    // Must be called with m_Mutex held
    if (m_VideoBuffer.empty()) {
        return;
    }

    Uint32 newestTimestamp = m_VideoBuffer.back().timestampMs;
    Uint32 cutoff = (newestTimestamp > BUFFER_DURATION_MS) ? (newestTimestamp - BUFFER_DURATION_MS) : 0;

    // Find the most recent keyframe that is at or before the cutoff.
    // Everything before that keyframe is useless (can't decode without it).
    size_t eraseUpTo = 0;
    bool foundExpiredKeyframe = false;
    for (size_t i = 0; i < m_VideoBuffer.size(); i++) {
        if (m_VideoBuffer[i].timestampMs > cutoff) {
            break; // Past the cutoff, stop searching
        }
        if (m_VideoBuffer[i].isKeyframe) {
            eraseUpTo = i;
            foundExpiredKeyframe = true;
        }
    }

    if (foundExpiredKeyframe && eraseUpTo > 0) {
        m_VideoBuffer.erase(m_VideoBuffer.begin(), m_VideoBuffer.begin() + eraseUpTo);

        // Trim audio to match the oldest remaining video timestamp
        if (!m_VideoBuffer.empty()) {
            Uint32 oldestVideoTs = m_VideoBuffer.front().timestampMs;
            while (!m_AudioBuffer.empty() && m_AudioBuffer.front().timestampMs < oldestVideoTs) {
                m_AudioBuffer.pop_front();
            }
        }
    }
}

void StreamRecorder::writeVideoData(const char* data, int size, bool isKeyframe)
{
    // Gate on buffering — active for the entire stream duration
    if (!SDL_AtomicGet(&m_IsBuffering)) {
        return;
    }

    SDL_LockMutex(m_Mutex);

    // Always request IDR every 2 seconds (whether buffering or recording)
    if (isKeyframe) {
        m_FramesSinceLastKeyframe = 0;
    } else {
        m_FramesSinceLastKeyframe++;
        if (m_FramesSinceLastKeyframe >= m_KeyframeInterval) {
            LiRequestIdrFrame();
            m_FramesSinceLastKeyframe = 0;
        }
    }

    if (SDL_AtomicGet(&m_IsRecording)) {
        // Recording mode: write directly to file
        if (!m_VideoFile) {
            SDL_UnlockMutex(m_Mutex);
            return;
        }

        // Skip frames until we get the first keyframe (after flush)
        if (!m_GotFirstKeyframe) {
            if (!isKeyframe) {
                SDL_UnlockMutex(m_Mutex);
                return;
            }
            m_GotFirstKeyframe = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "StreamRecorder: Got first keyframe, video recording active");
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
    }
    else {
        // Buffering mode: push to deque
        BufferedVideoFrame frame;
        frame.data.assign(data, data + size);
        frame.isKeyframe = isKeyframe;
        frame.timestampMs = SDL_GetTicks();
        m_VideoBuffer.push_back(std::move(frame));

        trimBuffers();
    }

    SDL_UnlockMutex(m_Mutex);
}

void StreamRecorder::writeAudioData(const void* data, int sizeBytes)
{
    // Gate on buffering — active for the entire stream duration
    if (!SDL_AtomicGet(&m_IsBuffering)) {
        return;
    }

    SDL_LockMutex(m_Mutex);

    if (SDL_AtomicGet(&m_IsRecording)) {
        // Recording mode: write directly to file
        if (!m_AudioFile) {
            SDL_UnlockMutex(m_Mutex);
            return;
        }

        fwrite(data, 1, sizeBytes, m_AudioFile);
        m_AudioDataSize += sizeBytes;
    }
    else {
        // Buffering mode: push to deque
        BufferedAudioChunk chunk;
        chunk.data.assign((const char*)data, (const char*)data + sizeBytes);
        chunk.timestampMs = SDL_GetTicks();
        m_AudioBuffer.push_back(std::move(chunk));
    }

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
