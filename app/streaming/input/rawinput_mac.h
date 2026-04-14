#pragma once

#ifdef __APPLE__

class MacRawTrackpad {
public:
    MacRawTrackpad();
    ~MacRawTrackpad();

    bool start();
    void stop();

    // Thread-safe drain of accumulated raw deltas.
    // Returns true if deltas were available (i.e. trackpad finger was moving).
    bool drainDeltas(double& dx, double& dy);

    bool isActive() const;

    // Flush pending deltas and reset tracking so the next finger
    // position is treated as a fresh start (no delta generated).
    // Call on mouse button press to absorb click displacement.
    void resetTracking();

    void setScaleFactor(double scale);

private:
    struct Impl;
    Impl* m_impl;
};

#endif // __APPLE__
