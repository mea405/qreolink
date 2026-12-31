#include "MpvWidget.h"

#include <clocale>
#include <cstring>

#include <QCoreApplication>
#include <QDebug>
#include <QMetaObject>
#include <QMouseEvent>
#include <QRandomGenerator>
#include <QShowEvent>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QTimer>
#include <QUrl>
#include <QWindow>

#include <mpv/client.h>
#include <mpv/render_gl.h>

namespace {
constexpr int kReconnectBaseMs = 1000;
constexpr int kReconnectMaxMs = 30000;
constexpr int kReconnectRefusedMinMs = 4000;
constexpr int kStreamResetMinIntervalMs = 8000;
constexpr int kKeyframeWaitFallbackMs = 8000;
constexpr int kStartupDecodeQuietMs = 300;
constexpr int kRtspTeardownMs = 800;
// Reolink rejects a new DESCRIBE/PLAY while the previous TCP session is still
// closing (avformat_open_input failed). Wait after mpv_terminate_destroy.
constexpr int kRtspPostCloseSettleMs = 500;
// mpv applies no network timeout to RTSP, so a connection that stays open
// without delivering data never produces END_FILE. Watch for frames instead.
constexpr int kWatchdogIntervalMs = 2000;
constexpr int kStreamOpenTimeoutMs = 40000;
constexpr int kStreamStallTimeoutMs = 20000;
}

MpvWidget::MpvWidget(QWidget* parent)
    : QOpenGLWidget(parent)
{
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    reconnectTimer_ = new QTimer(this);
    reconnectTimer_->setSingleShot(true);
    connect(reconnectTimer_, &QTimer::timeout, this, [this]() {
        tryReconnect();
    });
    teardownTimer_ = new QTimer(this);
    teardownTimer_->setSingleShot(true);
    connect(teardownTimer_, &QTimer::timeout, this, [this]() {
        onTeardownTimeout();
    });
    watchdogTimer_ = new QTimer(this);
    connect(watchdogTimer_, &QTimer::timeout, this, [this]() {
        checkStreamProgress();
    });
    streamProgress_.start();
    watchdogTimer_->start(kWatchdogIntervalMs);
    initMpv();
}

void MpvWidget::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        emit clicked();
        event->accept();
        return;
    }
    QOpenGLWidget::mousePressEvent(event);
}

MpvWidget::~MpvWidget()
{
    shuttingDown_.store(true, std::memory_order_release);
    ++playbackEpoch_;
    // ~QOpenGLWidget destroys the GL context after this body. A still-connected
    // &MpvWidget::onContextAboutToBeDestroyed then asserts (vtable already gone).
    unbindGlContext();
    disconnectOwnedTimers();
    cancelReconnect();

    if (mpv_ != nullptr && mpvInitialized_) {
        mpv_set_wakeup_callback(mpv_, nullptr, nullptr);
    }

    makeCurrent();
    cleanupRenderContext();
    doneCurrent();
    freeMpvHandle();
    QCoreApplication::removePostedEvents(this);
}

void MpvWidget::freeMpvHandle()
{
    if (mpv_ == nullptr) {
        mpvInitialized_ = false;
        return;
    }
    if (mpvInitialized_) {
        mpv_terminate_destroy(mpv_);
    } else {
        mpv_destroy(mpv_);
    }
    mpv_ = nullptr;
    mpvInitialized_ = false;
}

void MpvWidget::destroyMpv(bool resetTeardownState)
{
    cancelReconnect();

    if (mpv_ != nullptr && mpvInitialized_) {
        mpv_set_wakeup_callback(mpv_, nullptr, nullptr);
    }

    const bool hasGl = (context() != nullptr);
    if (hasGl) {
        makeCurrent();
    }
    cleanupRenderContext();
    unbindGlContext();
    if (hasGl) {
        doneCurrent();
    }

    freeMpvHandle();
    haveKeyframe_ = true;
    sawKeyframe_ = true;
    fileLoaded_ = false;
    wantLoad_ = false;
    loadfileActive_ = false;
    inTryStart_ = false;
    processEventsQueued_.store(false);
    if (resetTeardownState) {
        waitingForTeardown_ = false;
        teardownPhase_ = TeardownPhase::None;
        if (teardownTimer_ != nullptr) {
            teardownTimer_->stop();
        }
    }
}

bool MpvWidget::initMpv()
{
    if (mpvInitialized_) {
        return true;
    }
    if (mpv_ != nullptr) {
        // Leftover uninitialized handle — destroy before creating another.
        freeMpvHandle();
    }

    std::setlocale(LC_NUMERIC, "C");
    mpv_ = mpv_create();
    if (mpv_ == nullptr) {
        qWarning() << "mpv_create failed";
        return false;
    }

    mpv_set_option_string(mpv_, "terminal", "no");
    mpv_set_option_string(mpv_, "msg-level", "all=warn");
    mpv_set_option_string(mpv_, "osc", "no");
    mpv_set_option_string(mpv_, "osd-level", "0");
    mpv_set_option_string(mpv_, "input-default-bindings", "no");
    mpv_set_option_string(mpv_, "input-vo-keyboard", "no");
    mpv_set_option_string(mpv_, "input-cursor", "no");
    // Live RTSP: do not freeze on the last frame after disconnect.
    mpv_set_option_string(mpv_, "keep-open", "no");
    // Do not use profile=low-latency / video-latency-hacks: they set fflags=+nobuffer
    // and shrink decoder delay, which splits Reolink main-stream slices into fake
    // frames (h264 "top block unavailable" / "error while decoding MB 40 0").
    // untimed=yes is safe without those hacks: show a complete frame as soon as
    // it is decoded instead of waiting on Reolink's jumpy RTSP timestamps.
    mpv_set_option_string(mpv_, "untimed", "yes");
    mpv_set_option_string(mpv_, "video-sync", "desync");
    // Reolink RTSP timestamps jump between independent bases; waiting on them stalls video.
    mpv_set_option_string(mpv_, "correct-pts", "no");
    mpv_set_option_string(mpv_, "interpolation", "no");
    // Keep a short packet cache. cache=no + analyzeduration drops the PLAY IDR,
    // so single/main stays corrupt until the next GOP (often ~5s on Reolink).
    // Probe must be long enough for Reolink DESCRIBE/SPS; a 0.7s window opened
    // nothing. Do not keep a 3s live cache — that only adds delay on Wi-Fi main.
    mpv_set_option_string(mpv_, "cache", "yes");
    mpv_set_option_string(mpv_, "cache-secs", "1.0");
    mpv_set_option_string(mpv_, "cache-pause", "no");
    mpv_set_option_string(mpv_, "cache-pause-initial", "no");
    mpv_set_option_string(mpv_, "demuxer-readahead-secs", "0.5");
    mpv_set_option_string(mpv_, "demuxer-max-bytes", "8388608");
    mpv_set_option_string(mpv_, "demuxer-max-back-bytes", "1048576");
    // Reolink GOP is often 4–5s; after TEARDOWN the next SPS/IDR can be later.
    // 3s/2MB was not enough: "Could not find codec parameters / unspecified size".
    mpv_set_option_string(mpv_, "demuxer-lavf-analyzeduration", "8.0");
    mpv_set_option_string(mpv_, "demuxer-lavf-probesize", "8000000");
    mpv_set_option_string(mpv_, "rtsp-transport", "tcp");
    // Ignored by mpv for RTSP; stalled streams are caught by checkStreamProgress().
    mpv_set_option_string(mpv_, "network-timeout", "15");
    // Ignore broken DTS so lavf does not flush the decoder (that looks like
    // mid-GOP corruption). Do not add genpts: it turns each H.264 slice into
    // a fake frame (MB x 0 / top block unavailable).
    QByteArray lavfOpts =
        "stimeout=15000000,rw_timeout=15000000,fflags=+igndts";
    if (!audioEnabled_) {
        lavfOpts += ",allowed_media_types=video";
    }
    mpv_set_option_string(mpv_, "demuxer-lavf-o", lavfOpts.constData());
    mpv_set_option_string(mpv_, "audio", audioEnabled_ ? "auto" : "no");
    mpv_set_option_string(mpv_, "hwdec", "no");
    // Stop ffmpeg/libplacebo from probing CUDA on every mpv_create (no GPU decode).
    mpv_set_option_string(mpv_, "gpu-hwdec-interop", "no");
    // Frame-threaded H.264 + a mid-GOP RTSP join produces "top block unavailable" artifacts.
    mpv_set_option_string(mpv_, "vd-lavc-threads", "1");
    mpv_set_option_string(mpv_, "fbo-format", "rgba8");
    mpv_set_option_string(mpv_, "vo", "libmpv");

    if (mpv_initialize(mpv_) < 0) {
        qWarning() << "mpv_initialize failed";
        // Failed initialize leaves the handle uninitialized: mpv_destroy only.
        freeMpvHandle();
        return false;
    }

    mpv_request_log_messages(mpv_, "info");
    mpv_set_wakeup_callback(mpv_, &MpvWidget::onMpvWakeup, this);
    mpv_observe_property(mpv_, 0, "video-frame-info/picture-type", MPV_FORMAT_STRING);

    mpvInitialized_ = true;
    return true;
}

void MpvWidget::initializeGL()
{
    QOpenGLContext* currentContext = context();
    if (currentContext != glContext_) {
        cleanupRenderContext();
        bindGlContext(currentContext);
    }

    // Hide/show (other camera in single view) recreates the QOpenGLWidget
    // context. A still-playing mpv_handle must only get a new VO — loadfile
    // here issues a second RTSP PLAY on the same demuxer (alternating bad cseq).
    if (mpv_ != nullptr && mpvInitialized_) {
        initRenderContext();
    } else if (!intentionalStop_ && !currentUrl_.isEmpty() && wantLoad_) {
        if (!initMpv() || !initRenderContext()) {
            return;
        }
    } else {
        return;
    }

    if (loadfileActive_) {
        return;
    }
    tryStartStream();
}

bool MpvWidget::hasLiveSession() const
{
    if (waitingForTeardown_ || teardownPhase_ != TeardownPhase::None) {
        return true;
    }
    if (intentionalStop_ || currentUrl_.isEmpty()) {
        return false;
    }
    return mpv_ != nullptr || wantLoad_ || loadfileActive_ || streamLoadIssued_;
}

bool MpvWidget::isPlaying(const QString& url) const
{
    return !intentionalStop_ && currentUrl_ == url && hasLiveSession();
}

void MpvWidget::play(const QString& url, StartupHold hold)
{
    const bool switchingUrl = !currentUrl_.isEmpty() && currentUrl_ != url;
    holdUntilClean_ = (hold == StartupHold::UntilCleanFrame) || switchingUrl;

    // Same URL: skip only when loadfile actually started. streamLoadIssued_
    // alone is a pending start (hidden QOpenGLWidget often never reaches
    // glReady) — treat that as "retry", otherwise grid play() no-ops forever.
    if (!url.isEmpty() && url == currentUrl_ && !intentionalStop_
        && !waitingForTeardown_ && teardownPhase_ == TeardownPhase::None) {
        if (loadfileActive_) {
            maybeReleaseStartupHold();
            update();
            return;
        }
        wantLoad_ = true;
        if (mpv_ != nullptr) {
            tryStartStream();
            maybeReleaseStartupHold();
            update();
            return;
        }
    }

    const bool teardownInProgress =
        waitingForTeardown_ || teardownPhase_ != TeardownPhase::None;
    const bool needsTeardown = teardownInProgress || streamLoadIssued_ || loadfileActive_;
    intentionalStop_ = false;
    cancelReconnect();
    reconnectAttempt_ = 0;
    currentUrl_ = url;
    emitStatus(QStringLiteral("Connecting..."));

    streamLoadIssued_ = true;
    ++playbackEpoch_;
    if (teardownInProgress) {
        teardownDestroyOnly_ = false;
        wantLoad_ = true;
        return;
    }
    if (needsTeardown) {
        requestTeardown(false);
        return;
    }
    const int epoch = playbackEpoch_;
    QTimer::singleShot(0, this, [this, epoch]() {
        beginPlaybackIfCurrent(epoch);
    });
}

void MpvWidget::beginPlaybackIfCurrent(int epoch)
{
    if (shuttingDown_.load(std::memory_order_acquire)
        || epoch != playbackEpoch_ || intentionalStop_ || currentUrl_.isEmpty()) {
        return;
    }
    beginPlayback();
}

void MpvWidget::requestTeardown(bool destroyOnly)
{
    teardownDestroyOnly_ = destroyOnly;
    waitingForTeardown_ = true;
    wantLoad_ = !destroyOnly;
    if (teardownPhase_ == TeardownPhase::Stopping
        || teardownPhase_ == TeardownPhase::Settling) {
        return;
    }
    teardownPhase_ = TeardownPhase::Stopping;
    if (mpv_ != nullptr) {
        const char* cmd[] = {"stop", nullptr};
        mpv_command(mpv_, cmd);
        teardownTimer_->start(kRtspTeardownMs);
        return;
    }
    startPostCloseSettle();
}

void MpvWidget::startPostCloseSettle()
{
    teardownPhase_ = TeardownPhase::Settling;
    waitingForTeardown_ = true;
    if (mpv_ != nullptr) {
        // Close the TCP/RTSP session, then wait for the camera to drop it.
        destroyMpv(false);
    }
    teardownTimer_->start(kRtspPostCloseSettleMs);
}

void MpvWidget::onTeardownTimeout()
{
    if (teardownPhase_ == TeardownPhase::Stopping) {
        startPostCloseSettle();
        return;
    }
    if (teardownPhase_ != TeardownPhase::Settling) {
        return;
    }

    teardownPhase_ = TeardownPhase::None;
    waitingForTeardown_ = false;
    if (teardownDestroyOnly_ || intentionalStop_ || currentUrl_.isEmpty()) {
        emit teardownFinished();
        return;
    }
    beginPlayback();
}

void MpvWidget::beginPlayback()
{
    startingPlayback_ = true;
    streamLoadIssued_ = true;
    wantLoad_ = false;
    waitingForTeardown_ = false;
    teardownPhase_ = TeardownPhase::None;
    if (mpv_ != nullptr) {
        destroyMpv(true);
    }

    if (!initMpv()) {
        startingPlayback_ = false;
        emitStatus(QStringLiteral("mpv init failed"));
        return;
    }

    startingPlayback_ = false;
    wantLoad_ = true;
    tryStartStream();
    update();
}

void MpvWidget::loadCurrentUrl()
{
    if (mpv_ == nullptr || currentUrl_.isEmpty() || intentionalStop_ || loadfileActive_) {
        return;
    }

    streamLoadIssued_ = true;
    resetKeyframeGate();

    const QByteArray utf8 = currentUrl_.toUtf8();
    const char* cmd[] = {"loadfile", utf8.constData(), "replace", nullptr};
    if (mpv_command(mpv_, cmd) < 0) {
        streamLoadIssued_ = false;
        loadfileActive_ = false;
        qWarning() << "Failed to start stream:" << currentUrl_;
        emitStatus(QStringLiteral("Failed to start stream command"));
        scheduleReconnect(QStringLiteral("load failed"));
        return;
    }
    loadfileActive_ = true;
    applyAudioSetting();
}

bool MpvWidget::glReady() const
{
    return context() != nullptr && defaultFramebufferObject() != 0 && width() >= 2 && height() >= 2;
}

void MpvWidget::tryStartStream()
{
    if (loadfileActive_ || !wantLoad_ || inTryStart_ || startingPlayback_ || waitingForTeardown_
        || teardownPhase_ != TeardownPhase::None || mpv_ == nullptr || currentUrl_.isEmpty()
        || intentionalStop_) {
        return;
    }
    if (!glReady()) {
        return;
    }

    inTryStart_ = true;
    if (mpvRender_ == nullptr) {
        makeCurrent();
        const bool ok = initRenderContext();
        if (ok && glContext_ == nullptr) {
            bindGlContext(context());
        }
        doneCurrent();
        if (!ok) {
            inTryStart_ = false;
            return;
        }
    }

    wantLoad_ = false;
    loadCurrentUrl();
    applyAudioSetting();
    inTryStart_ = false;
}

void MpvWidget::resizeGL(int, int)
{
    if (!loadfileActive_) {
        tryStartStream();
    }
}

void MpvWidget::showEvent(QShowEvent* event)
{
    QOpenGLWidget::showEvent(event);
    if (!loadfileActive_) {
        tryStartStream();
    }
    maybeReleaseStartupHold();
    update();
}

void MpvWidget::stop()
{
    ++playbackEpoch_;
    intentionalStop_ = true;
    waitingForTeardown_ = true;
    cancelReconnect();
    reconnectAttempt_ = 0;
    currentUrl_.clear();
    streamLoadIssued_ = false;
    loadfileActive_ = false;
    wantLoad_ = false;

    if (teardownPhase_ != TeardownPhase::None) {
        teardownDestroyOnly_ = true;
        emitStatus(QStringLiteral("Stopped"));
        return;
    }
    if (mpv_ == nullptr) {
        waitingForTeardown_ = false;
        emitStatus(QStringLiteral("Stopped"));
        emit teardownFinished();
        return;
    }

    requestTeardown(true);
    emitStatus(QStringLiteral("Stopped"));
}

void MpvWidget::applyAudioSetting()
{
    if (mpv_ == nullptr) {
        return;
    }
    const char* value = audioEnabled_ ? "auto" : "no";
    if (mpv_set_property_string(mpv_, "audio", value) < 0) {
        qWarning() << "mpv_set_property audio failed";
    }
}

void MpvWidget::setAudioEnabled(bool enabled)
{
    const bool changed = (audioEnabled_ != enabled);
    audioEnabled_ = enabled;
    applyAudioSetting();
    if (!changed || currentUrl_.isEmpty() || intentionalStop_) {
        return;
    }
    // RTSP SETUP with/without audio must be redone; toggling the mpv property is not enough.
    const QString url = currentUrl_;
    const StartupHold hold = holdUntilClean_ ? StartupHold::UntilCleanFrame : StartupHold::None;
    currentUrl_.clear();
    play(url, hold);
}

void MpvWidget::cancelReconnect()
{
    reconnectPending_ = false;
    watchdogReconnect_ = false;
    if (reconnectTimer_ != nullptr) {
        reconnectTimer_->stop();
    }
}

void MpvWidget::scheduleReconnect(const QString& reason)
{
    if (intentionalStop_ || currentUrl_.isEmpty() || reconnectPending_) {
        return;
    }

    reconnectPending_ = true;
    int delayMs = qMin(kReconnectMaxMs, kReconnectBaseMs * (1 << qMin(reconnectAttempt_, 5)));
    // Never-opened RTSP (connection refused): do not hammer the camera.
    if (!fileLoaded_) {
        delayMs = qMax(delayMs, kReconnectRefusedMinMs);
    }
    const int jitter = qMax(1, delayMs / 5);
    delayMs = qBound(kReconnectBaseMs,
                     delayMs - jitter + static_cast<int>(QRandomGenerator::global()->bounded(2 * jitter + 1)),
                     kReconnectMaxMs);
    ++reconnectAttempt_;

    emitStatus(QStringLiteral("Reconnecting in %1s… (%2)")
                   .arg((delayMs + 999) / 1000)
                   .arg(reason));
    reconnectTimer_->start(delayMs);
}

void MpvWidget::tryReconnect()
{
    reconnectPending_ = false;
    const bool fromWatchdog = watchdogReconnect_;
    watchdogReconnect_ = false;
    if (intentionalStop_ || currentUrl_.isEmpty()) {
        return;
    }

    emitStatus(QStringLiteral("Reconnecting…"));

    // Connection never came up (refused / avformat_open_input): keep the mpv
    // handle and issue loadfile again instead of a full RTSP teardown.
    // A stalled load is still active, so it needs the full teardown below.
    if (!fromWatchdog && !fileLoaded_ && mpv_ != nullptr && !waitingForTeardown_
        && teardownPhase_ == TeardownPhase::None) {
        loadfileActive_ = false;
        wantLoad_ = true;
        tryStartStream();
        return;
    }

    const QString url = currentUrl_;
    const StartupHold hold = holdUntilClean_ ? StartupHold::UntilCleanFrame : StartupHold::None;
    const int attempts = reconnectAttempt_;
    currentUrl_.clear();
    play(url, hold);
    if (fromWatchdog) {
        // Keep the backoff growing while the camera keeps stalling.
        reconnectAttempt_ = attempts;
    }
}

void MpvWidget::noteFrameProgress()
{
    if (mpvRender_ == nullptr || !fileLoaded_) {
        return;
    }
    mpv_render_frame_info info{};
    if (mpv_render_context_get_info(mpvRender_, {MPV_RENDER_PARAM_NEXT_FRAME_INFO, &info}) < 0) {
        return;
    }
    // Redraws of the same picture (resize, expose) do not mean the stream is alive.
    const bool newFrame = (info.flags & MPV_RENDER_FRAME_INFO_PRESENT)
        && !(info.flags & (MPV_RENDER_FRAME_INFO_REDRAW | MPV_RENDER_FRAME_INFO_REPEAT));
    if (newFrame) {
        streamProgress_.restart();
    }
}

void MpvWidget::checkStreamProgress()
{
    const bool idle = intentionalStop_ || currentUrl_.isEmpty() || reconnectPending_
        || startingPlayback_ || waitingForTeardown_ || teardownPhase_ != TeardownPhase::None;
    // wantLoad_ means the start is waiting for a GL surface, e.g. in a hidden
    // tile. Restarting would not help there.
    if (idle || (wantLoad_ && !loadfileActive_)) {
        streamProgress_.restart();
        return;
    }

    const bool opening = loadfileActive_ && !fileLoaded_;
    const qint64 elapsedMs = streamProgress_.elapsed();
    if (elapsedMs < (opening ? kStreamOpenTimeoutMs : kStreamStallTimeoutMs)) {
        return;
    }

    QString reason = QStringLiteral("no video frames");
    if (opening) {
        reason = QStringLiteral("stream open timeout");
    } else if (!loadfileActive_) {
        reason = QStringLiteral("stream not running");
    }
    const QUrl url(currentUrl_);
    qWarning().noquote() << QStringLiteral("Stream watchdog: %1%2: %3 for %4s, reconnecting")
                                .arg(url.host(), url.path(), reason)
                                .arg(elapsedMs / 1000);
    streamProgress_.restart();
    scheduleReconnect(reason);
    watchdogReconnect_ = reconnectPending_;
}

void MpvWidget::replayCurrentUrl()
{
    if (intentionalStop_ || currentUrl_.isEmpty() || startingPlayback_) {
        return;
    }
    const QString url = currentUrl_;
    const StartupHold hold = holdUntilClean_ ? StartupHold::UntilCleanFrame : StartupHold::None;
    currentUrl_.clear();
    play(url, hold);
}

void MpvWidget::noteUnstableStream(const QString& text)
{
    if (intentionalStop_ || currentUrl_.isEmpty() || startingPlayback_) {
        return;
    }
    if (streamResetTimer_.isValid() && streamResetTimer_.elapsed() < kStreamResetMinIntervalMs) {
        return;
    }

    // DTS jumps are normal on some Reolink models and must not restart RTSP.
    // A real session desync is RTP "bad cseq".
    if (!text.contains(QStringLiteral("bad cseq"), Qt::CaseInsensitive)) {
        return;
    }

    streamResetTimer_.restart();
    QTimer::singleShot(0, this, [this]() {
        if (!shuttingDown_.load(std::memory_order_acquire)) {
            replayCurrentUrl();
        }
    });
}

bool MpvWidget::initRenderContext()
{
    if (mpv_ == nullptr) {
        return false;
    }
    if (mpvRender_ != nullptr) {
        return true;
    }

    mpv_opengl_init_params glInitParams;
    glInitParams.get_proc_address = &MpvWidget::getProcAddress;
    glInitParams.get_proc_address_ctx = this;
    const char* apiType = MPV_RENDER_API_TYPE_OPENGL;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(apiType)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInitParams},
        {MPV_RENDER_PARAM_INVALID, nullptr}
    };

    if (mpv_render_context_create(&mpvRender_, mpv_, params) < 0) {
        qWarning() << "mpv_render_context_create failed";
        mpvRender_ = nullptr;
        emitStatus(QStringLiteral("Render context init failed"));
        return false;
    }

    mpv_render_context_set_update_callback(mpvRender_, &MpvWidget::onUpdate, this);
    return true;
}

void MpvWidget::cleanupRenderContext()
{
    if (mpvRender_ == nullptr) {
        return;
    }

    mpv_render_context_set_update_callback(mpvRender_, nullptr, nullptr);
    mpv_render_context_free(mpvRender_);
    mpvRender_ = nullptr;
}

void MpvWidget::unbindGlContext()
{
    if (glContext_ == nullptr) {
        return;
    }
    disconnect(glContext_, &QOpenGLContext::aboutToBeDestroyed, this, nullptr);
    glContext_ = nullptr;
}

void MpvWidget::bindGlContext(QOpenGLContext* ctx)
{
    if (glContext_ == ctx) {
        return;
    }
    unbindGlContext();
    glContext_ = ctx;
    if (glContext_ == nullptr) {
        return;
    }
    // Lambda (QObject context), not &MpvWidget::… — ~QOpenGLWidget must not
    // invoke a MpvWidget PMF after this destructor has already run.
    connect(glContext_, &QOpenGLContext::aboutToBeDestroyed, this, [this]() {
        if (!shuttingDown_.load(std::memory_order_acquire)) {
            onContextAboutToBeDestroyed();
        }
    }, Qt::DirectConnection);
}

void MpvWidget::disconnectOwnedTimers()
{
    if (reconnectTimer_ != nullptr) {
        reconnectTimer_->stop();
        disconnect(reconnectTimer_, nullptr, this, nullptr);
    }
    if (teardownTimer_ != nullptr) {
        teardownTimer_->stop();
        disconnect(teardownTimer_, nullptr, this, nullptr);
    }
    if (watchdogTimer_ != nullptr) {
        watchdogTimer_->stop();
        disconnect(watchdogTimer_, nullptr, this, nullptr);
    }
}

void MpvWidget::onContextAboutToBeDestroyed()
{
    // Screen/hotplug can recreate QOpenGLWidget context; force libmpv context rebuild.
    // mpv_render_context_free() requires its own GL context to be current.
    makeCurrent();
    cleanupRenderContext();
    doneCurrent();
    glContext_ = nullptr;
}

void MpvWidget::requestRender()
{
    noteFrameProgress();

    // Qt drops update() for hidden widgets and unexposed windows (minimized,
    // or occluded on Wayland); mpv then waits for every frame until its
    // render timeout and falls behind live.
    const QWindow* handle = window()->windowHandle();
    if (isVisible() && handle != nullptr && handle->isExposed()) {
        update();
        return;
    }
    if (mpvRender_ == nullptr || context() == nullptr) {
        return;
    }
    makeCurrent();
    const qreal dpr = devicePixelRatioF();
    mpv_opengl_fbo fbo{static_cast<int>(defaultFramebufferObject()),
                       static_cast<int>(width() * dpr), static_cast<int>(height() * dpr), 0};
    int skip = 1;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
        {MPV_RENDER_PARAM_SKIP_RENDERING, &skip},
        {MPV_RENDER_PARAM_INVALID, nullptr}
    };
    mpv_render_context_render(mpvRender_, params);
    doneCurrent();
}

void MpvWidget::onUpdate(void* ctx)
{
    auto* self = static_cast<MpvWidget*>(ctx);
    if (self == nullptr || self->shuttingDown_.load(std::memory_order_acquire)) {
        return;
    }
    // Queue on QObject, not MpvWidget: a MpvWidget-typed invoke asserts after ~MpvWidget().
    QMetaObject::invokeMethod(static_cast<QObject*>(self), [self]() {
        if (!self->shuttingDown_.load(std::memory_order_acquire)) {
            self->requestRender();
        }
    }, Qt::QueuedConnection);
}

void MpvWidget::onMpvWakeup(void* ctx)
{
    auto* self = static_cast<MpvWidget*>(ctx);
    if (self == nullptr || self->shuttingDown_.load(std::memory_order_acquire)) {
        return;
    }

    bool expected = false;
    if (!self->processEventsQueued_.compare_exchange_strong(expected, true)) {
        return;
    }

    QMetaObject::invokeMethod(static_cast<QObject*>(self), [self]() {
        if (!self->shuttingDown_.load(std::memory_order_acquire)) {
            self->processEvents();
        }
    }, Qt::QueuedConnection);
}

void* MpvWidget::getProcAddress(void* ctx, const char* name)
{
    auto* self = static_cast<MpvWidget*>(ctx);
    if (self == nullptr || self->shuttingDown_.load(std::memory_order_acquire)) {
        return nullptr;
    }
    auto* glContext = self->context();
    if (glContext == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<void*>(glContext->getProcAddress(QByteArray(name)));
}

void MpvWidget::resetKeyframeGate()
{
    haveKeyframe_ = !holdUntilClean_;
    sawKeyframe_ = haveKeyframe_;
    fileLoaded_ = false;
    readySignaled_ = false;
    lastStartupDecodeError_.invalidate();
    // Started on FILE_LOADED: the RTSP probe can take as long as the fallback.
    keyframeWait_.invalidate();
    streamProgress_.restart();
}

void MpvWidget::notePictureType(const char* type)
{
    if (haveKeyframe_ || type == nullptr || type[0] == '\0') {
        return;
    }
    // I / SI: first clean picture after a live RTSP join (often mid-GOP until IDR).
    if (type[0] == 'I' || std::strcmp(type, "SI") == 0) {
        sawKeyframe_ = true;
        maybeReleaseStartupHold();
    }
}

void MpvWidget::noteStartupDecodeError()
{
    if (haveKeyframe_ || !holdUntilClean_) {
        return;
    }
    lastStartupDecodeError_.restart();
}

void MpvWidget::signalDisplayReady()
{
    haveKeyframe_ = true;
    if (!readySignaled_) {
        readySignaled_ = true;
        emit playbackReady();
    }
    update();
}

void MpvWidget::maybeReleaseStartupHold()
{
    if (haveKeyframe_ || !holdUntilClean_) {
        return;
    }
    const bool timedOut = keyframeWait_.isValid() && keyframeWait_.elapsed() >= kKeyframeWaitFallbackMs;
    const bool quiet = !lastStartupDecodeError_.isValid()
        || lastStartupDecodeError_.elapsed() >= kStartupDecodeQuietMs;
    if (sawKeyframe_ && quiet) {
        signalDisplayReady();
        return;
    }
    if (timedOut) {
        if (!readySignaled_) {
            readySignaled_ = true;
            emit playbackUnusable();
        }
    }
}

bool MpvWidget::isIgnorableGlLog(const QString& text) const
{
    return text.contains(QStringLiteral("after creating texture: OpenGL error"),
                         Qt::CaseInsensitive);
}

void MpvWidget::paintGL()
{
    if (!loadfileActive_) {
        tryStartStream();
    }

    auto clearBlack = []() {
        auto* gl = QOpenGLContext::currentContext();
        if (gl != nullptr) {
            auto* f = gl->functions();
            f->glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            f->glClear(GL_COLOR_BUFFER_BIT);
        }
    };

    if (mpvRender_ == nullptr || !glReady()) {
        clearBlack();
        return;
    }
    // A repaint may consume the frame before the queued requestRender() runs.
    noteFrameProgress();

    const qreal dpr = devicePixelRatioF();
    mpv_opengl_fbo fbo;
    fbo.fbo = static_cast<int>(defaultFramebufferObject());
    fbo.w = static_cast<int>(width() * dpr);
    fbo.h = static_cast<int>(height() * dpr);
    fbo.internal_format = GL_RGBA8;
    int flipY = 1;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
        {MPV_RENDER_PARAM_FLIP_Y, &flipY},
        {MPV_RENDER_PARAM_INVALID, nullptr}
    };
    mpv_render_context_render(mpvRender_, params);

    if (!haveKeyframe_ && mpv_ != nullptr) {
        char* type = nullptr;
        if (mpv_get_property(mpv_, "video-frame-info/picture-type", MPV_FORMAT_STRING, &type) >= 0) {
            notePictureType(type);
            mpv_free(type);
        }
        maybeReleaseStartupHold();
    }
    if (!haveKeyframe_) {
        clearBlack();
    }
}

void MpvWidget::emitStatus(const QString& status)
{
    if (status == lastStatus_) {
        return;
    }
    lastStatus_ = status;
    emit statusChanged(status);
}

void MpvWidget::processEvents()
{
    processEventsQueued_.store(false);

    if (shuttingDown_.load(std::memory_order_acquire) || mpv_ == nullptr) {
        return;
    }

    mpv_handle* const handle = mpv_;
    while (mpv_ == handle && !shuttingDown_.load(std::memory_order_acquire)) {
        mpv_event* event = mpv_wait_event(handle, 0.0);
        if (event == nullptr || event->event_id == MPV_EVENT_NONE) {
            break;
        }

        switch (event->event_id) {
        case MPV_EVENT_PROPERTY_CHANGE: {
            auto* prop = static_cast<mpv_event_property*>(event->data);
            if (prop != nullptr && prop->name != nullptr
                && std::strcmp(prop->name, "video-frame-info/picture-type") == 0
                && prop->format == MPV_FORMAT_STRING && prop->data != nullptr) {
                notePictureType(*static_cast<const char**>(prop->data));
            }
            break;
        }
        case MPV_EVENT_START_FILE:
            emitStatus(QStringLiteral("Opening stream..."));
            break;
        case MPV_EVENT_FILE_LOADED:
            reconnectAttempt_ = 0;
            fileLoaded_ = true;
            keyframeWait_.restart();
            streamProgress_.restart();
            cancelReconnect();
            emitStatus(QStringLiteral("Playing"));
            maybeReleaseStartupHold();
            break;
        case MPV_EVENT_END_FILE: {
            auto* end = static_cast<mpv_event_end_file*>(event->data);
            loadfileActive_ = false;
            if (waitingForTeardown_ || teardownPhase_ == TeardownPhase::Stopping) {
                teardownTimer_->stop();
                teardownTimer_->start(0);
                break;
            }
            if (intentionalStop_ || currentUrl_.isEmpty()) {
                break;
            }

            // Do not reconnect after an explicit stop/quit.
            if (end != nullptr
                && (end->reason == MPV_END_FILE_REASON_STOP
                    || end->reason == MPV_END_FILE_REASON_QUIT)) {
                break;
            }

            QString reason = QStringLiteral("stream ended");
            if (end != nullptr && end->error < 0) {
                reason = QString::fromUtf8(mpv_error_string(end->error));
                emitStatus(QStringLiteral("Playback error: %1").arg(reason));
            } else {
                emitStatus(QStringLiteral("Stream ended"));
            }
            scheduleReconnect(reason);
            break;
        }
        case MPV_EVENT_LOG_MESSAGE: {
            auto* log = static_cast<mpv_event_log_message*>(event->data);
            if (log == nullptr) {
                break;
            }

            const QString level = QString::fromUtf8(log->level ? log->level : "");
            const QString text = QString::fromUtf8(log->text ? log->text : "").trimmed();
            if (text.isEmpty()) {
                break;
            }
            if (isIgnorableGlLog(text)
                || text.contains(QStringLiteral("DTS discontinuity"), Qt::CaseInsensitive)
                || text.contains(QStringLiteral("client removed during hook handling"),
                                 Qt::CaseInsensitive)
                || text.contains(QStringLiteral("Immediate exit requested"), Qt::CaseInsensitive)
                || text.contains(QStringLiteral("libcuda"), Qt::CaseInsensitive)) {
                break;
            }
            if (text.contains(QStringLiteral("h264:"), Qt::CaseInsensitive)
                || text.contains(QStringLiteral("error while decoding"), Qt::CaseInsensitive)
                || text.contains(QStringLiteral("top block unavailable"), Qt::CaseInsensitive)
                || text.contains(QStringLiteral("cabac decode"), Qt::CaseInsensitive)) {
                noteStartupDecodeError();
            }
            noteUnstableStream(text);
            if (text.contains(QStringLiteral("unspecified size"), Qt::CaseInsensitive)
                || text.contains(QStringLiteral("Could not find codec parameters"),
                                 Qt::CaseInsensitive)) {
                scheduleReconnect(QStringLiteral("rtsp probe failed"));
            }
            if (text.contains(QStringLiteral("bad cseq"), Qt::CaseInsensitive)) {
                break;
            }

            if (level == QStringLiteral("error") || level == QStringLiteral("fatal")) {
                emitStatus(QStringLiteral("mpv %1: %2").arg(level, text));
                qWarning() << "mpv" << level << text;
            } else if (level == QStringLiteral("warn")) {
                const QString low = text.toLower();
                if (low.contains(QStringLiteral("401"))
                    || low.contains(QStringLiteral("unauthorized"))
                    || low.contains(QStringLiteral("forbidden"))
                    || low.contains(QStringLiteral("timed out"))
                    || low.contains(QStringLiteral("not found"))
                    || low.contains(QStringLiteral("rtsp"))
                    || low.contains(QStringLiteral("tcp"))) {
                    emitStatus(QStringLiteral("mpv warn: %1").arg(text));
                }
                qWarning() << "mpv warn" << text;
            }
            break;
        }
        default:
            break;
        }
    }
}
