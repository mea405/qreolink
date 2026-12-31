#pragma once

#include <QElapsedTimer>
#include <QOpenGLWidget>
#include <QString>

class QMouseEvent;
class QShowEvent;
class QTimer;

#include <atomic>

struct mpv_handle;
struct mpv_render_context;
class QOpenGLContext;

class MpvWidget : public QOpenGLWidget {
    Q_OBJECT

public:
    explicit MpvWidget(QWidget* parent = nullptr);
    ~MpvWidget() override;

    enum class StartupHold {
        None,
        UntilCleanFrame
    };

    void play(const QString& url, StartupHold hold = StartupHold::None);
    void stop();
    void setAudioEnabled(bool enabled);
    bool hasLiveSession() const;
    bool isPlaying(const QString& url) const;

signals:
    void statusChanged(const QString& status);
    void clicked();
    void playbackReady();
    void playbackUnusable();
    void teardownFinished();

private:
    void initializeGL() override;
    void resizeGL(int w, int h) override;
    void paintGL() override;
    void showEvent(QShowEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    bool initMpv();
    enum class TeardownPhase {
        None,
        Stopping,
        Settling
    };

    void freeMpvHandle();
    void destroyMpv(bool resetTeardownState = true);
    void beginPlayback();
    void loadCurrentUrl();
    void tryStartStream();
    bool glReady() const;
    void requestTeardown(bool destroyOnly);
    void startPostCloseSettle();
    void onTeardownTimeout();
    void applyAudioSetting();
    void processEvents();
    void beginPlaybackIfCurrent(int epoch);
    void emitStatus(const QString& status);
    bool initRenderContext();
    void cleanupRenderContext();
    void bindGlContext(QOpenGLContext* ctx);
    void unbindGlContext();
    void disconnectOwnedTimers();
    void onContextAboutToBeDestroyed();
    void requestRender();
    void scheduleReconnect(const QString& reason);
    void cancelReconnect();
    void tryReconnect();
    void noteFrameProgress();
    void checkStreamProgress();
    void noteUnstableStream(const QString& text);
    void replayCurrentUrl();
    void resetKeyframeGate();
    void notePictureType(const char* type);
    void noteStartupDecodeError();
    void maybeReleaseStartupHold();
    void signalDisplayReady();
    bool isIgnorableGlLog(const QString& text) const;
    static void onMpvWakeup(void* ctx);
    static void onUpdate(void* ctx);
    static void* getProcAddress(void* ctx, const char* name);

    mpv_handle* mpv_ = nullptr;
    mpv_render_context* mpvRender_ = nullptr;
    QString lastStatus_;
    QString currentUrl_;
    bool mpvInitialized_ = false;
    bool intentionalStop_ = false;
    bool streamLoadIssued_ = false;
    bool loadfileActive_ = false;
    bool startingPlayback_ = false;
    bool wantLoad_ = false;
    bool inTryStart_ = false;
    bool waitingForTeardown_ = false;
    bool teardownDestroyOnly_ = false;
    TeardownPhase teardownPhase_ = TeardownPhase::None;
    bool audioEnabled_ = false;
    bool reconnectPending_ = false;
    bool watchdogReconnect_ = false;
    bool haveKeyframe_ = true;
    bool sawKeyframe_ = true;
    bool fileLoaded_ = false;
    bool holdUntilClean_ = false;
    bool readySignaled_ = false;
    int reconnectAttempt_ = 0;
    int playbackEpoch_ = 0;
    QTimer* reconnectTimer_ = nullptr;
    QTimer* teardownTimer_ = nullptr;
    QTimer* watchdogTimer_ = nullptr;
    QElapsedTimer streamProgress_;
    QElapsedTimer streamResetTimer_;
    QElapsedTimer keyframeWait_;
    QElapsedTimer lastStartupDecodeError_;
    QOpenGLContext* glContext_ = nullptr;
    std::atomic_bool processEventsQueued_ = false;
    std::atomic_bool shuttingDown_ = false;
};
