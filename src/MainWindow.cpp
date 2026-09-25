#include "MainWindow.h"

#include "MpvWidget.h"
#include "ReolinkCgiClient.h"

#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QPushButton>
#include <QShortcut>
#include <QSettings>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent)
    , cameras_(loadCameras())
    , cgiClient_(new ReolinkCgiClient(this))
{
    setWindowTitle(QStringLiteral("qreolink"));
    resize(1400, 900);
    buildUi();
    connect(cgiClient_, &ReolinkCgiClient::finished, this,
            [this](bool ok, const QString& message) {
                setRebootButtonsEnabled(true);
                if (ok) {
                    QMessageBox::information(this, QStringLiteral("Reboot"), message);
                } else {
                    QMessageBox::warning(this, QStringLiteral("Reboot"), message);
                }
            });
    updateLayoutAndStreams();
}

QVector<CameraConfig> MainWindow::loadCameras()
{
    QSettings settings(QStringLiteral("qreolink"), QStringLiteral("qreolink"));
    const int count = settings.value(QStringLiteral("cameras/count"), 4).toInt();

    QVector<CameraConfig> list;
    list.reserve(count);

    for (int i = 0; i < count; ++i) {
        const QString key = QStringLiteral("cameras/%1/").arg(i);
        CameraConfig camera;
        camera.name = settings.value(key + QStringLiteral("name"),
                                     QStringLiteral("Camera %1").arg(i + 1)).toString();
        camera.host = settings.value(key + QStringLiteral("host"),
                                     QStringLiteral("192.168.11.%1").arg(226 + i)).toString();
        camera.username = settings.value(key + QStringLiteral("username"),
                                         QStringLiteral("admin")).toString();
        camera.password = settings.value(key + QStringLiteral("password"),
                                         QStringLiteral("change-me")).toString();
        camera.mainPath = settings.value(key + QStringLiteral("mainPath"),
                                         QStringLiteral("h264Preview_01_main")).toString();
        camera.subPath = settings.value(key + QStringLiteral("subPath"),
                                        QStringLiteral("h264Preview_01_sub")).toString();
        camera.rebootEnabled = settings.value(key + QStringLiteral("rebootEnabled"), true).toBool();
        list.push_back(camera);
    }

    return list;
}

void MainWindow::saveCameras(const QVector<CameraConfig>& cameras)
{
    QSettings settings(QStringLiteral("qreolink"), QStringLiteral("qreolink"));
    settings.setValue(QStringLiteral("cameras/count"), cameras.size());

    for (int i = 0; i < cameras.size(); ++i) {
        const QString key = QStringLiteral("cameras/%1/").arg(i);
        settings.setValue(key + QStringLiteral("name"), cameras[i].name);
        settings.setValue(key + QStringLiteral("host"), cameras[i].host);
        settings.setValue(key + QStringLiteral("username"), cameras[i].username);
        settings.setValue(key + QStringLiteral("password"), cameras[i].password);
        settings.setValue(key + QStringLiteral("mainPath"), cameras[i].mainPath);
        settings.setValue(key + QStringLiteral("subPath"), cameras[i].subPath);
        settings.setValue(key + QStringLiteral("rebootEnabled"), cameras[i].rebootEnabled);
    }
}

void MainWindow::buildUi()
{
    central_ = new QWidget(this);
    setCentralWidget(central_);

    auto* escShortcut = new QShortcut(QKeySequence(Qt::Key_Escape), this);
    connect(escShortcut, &QShortcut::activated, this, [this]() {
        if (singleIndex_ >= 0) {
            singleIndex_ = -1;
            updateLayoutAndStreams();
        }
    });

    const auto bindArrow = [this](int key) {
        auto* shortcut = new QShortcut(QKeySequence(key), this);
        shortcut->setContext(Qt::WindowShortcut);
        connect(shortcut, &QShortcut::activated, this, [this, key]() {
            singleViewArrowNavigate(key);
        });
    };
    bindArrow(Qt::Key_Left);
    bindArrow(Qt::Key_Right);

    auto* outer = new QVBoxLayout(central_);
    outer->setContentsMargins(8, 8, 8, 8);
    outer->setSpacing(8);

    auto* topBar = new QHBoxLayout();
    topBar->addStretch();
    auto* settingsButton = new QPushButton(QStringLiteral("Settings"), central_);
    topBar->addWidget(settingsButton);
    outer->addLayout(topBar);
    connect(settingsButton, &QPushButton::clicked, this, &MainWindow::openSettingsDialog);

    grid_ = new QGridLayout();
    grid_->setSpacing(8);
    outer->addLayout(grid_);

    for (int i = 0; i < cameras_.size(); ++i) {
        Tile tile;
        tile.container = new QWidget(central_);
        auto* layout = new QVBoxLayout(tile.container);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(4);

        auto* header = new QHBoxLayout();
        tile.title = new QLabel(cameras_[i].name, tile.container);
        tile.toggleButton = new QPushButton(QStringLiteral("Single"), tile.container);
        tile.rebootButton = new QPushButton(QStringLiteral("Reboot"), tile.container);
        tile.rebootButton->setToolTip(
            QStringLiteral("Reboot this camera via CGI API (disable in Settings for cameras without web UI)"));
        tile.rebootButton->setVisible(cameras_[i].rebootEnabled);
        tile.audioButton = new QPushButton(QStringLiteral("Audio"), tile.container);
        tile.audioButton->setCheckable(true);
        tile.audioButton->setVisible(false);
        tile.audioButton->setToolTip(QStringLiteral("Enable audio from the main stream (single view only)"));
        header->addWidget(tile.title);
        header->addStretch();
        header->addWidget(tile.audioButton);
        header->addWidget(tile.rebootButton);
        header->addWidget(tile.toggleButton);

        tile.videoHost = new QWidget(tile.container);
        tile.videoHost->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        auto* overlay = new QGridLayout(tile.videoHost);
        overlay->setContentsMargins(0, 0, 0, 0);
        overlay->setSpacing(0);
        tile.player = new MpvWidget(tile.videoHost);
        overlay->addWidget(tile.player, 0, 0);
        tile.status = new QLabel(QStringLiteral("Idle"), tile.container);
        tile.status->setStyleSheet(QStringLiteral("color: #b0b0b0;"));
        layout->addLayout(header);
        layout->addWidget(tile.videoHost, 1);
        layout->addWidget(tile.status);

        connect(tile.toggleButton, &QPushButton::clicked, this, [this, i]() {
            toggleSingleView(i);
        });
        connect(tile.rebootButton, &QPushButton::clicked, this, [this, i]() {
            rebootCamera(i);
        });
        connect(tile.audioButton, &QPushButton::toggled, this, [this, i](bool on) {
            if (singleIndex_ != i || i < 0 || i >= tiles_.size()) {
                return;
            }
            if (tiles_[i].mainPlayer != nullptr) {
                tiles_[i].mainPlayer->setAudioEnabled(on);
            }
        });
        connect(tile.player, &MpvWidget::statusChanged, this, [this, i](const QString& status) {
            if (i >= 0 && i < tiles_.size() && tiles_[i].status != nullptr) {
                tiles_[i].status->setText(status);
            }
        });
        connect(tile.player, &MpvWidget::clicked, this, [this, i]() {
            if (singleIndex_ >= 0) {
                return;
            }
            singleIndex_ = i;
            updateLayoutAndStreams();
        });
        connect(tile.player, &MpvWidget::teardownFinished, this, [this, i]() {
            onCameraSessionReleased(i);
        }, Qt::QueuedConnection);

        tile.container->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        grid_->addWidget(tile.container, i / 2, i % 2);
        tiles_.push_back(tile);
    }
    applyGridStretch();
}

void MainWindow::toggleSingleView(int cameraIndex)
{
    if (singleIndex_ == cameraIndex) {
        singleIndex_ = -1;
    } else {
        singleIndex_ = cameraIndex;
    }

    updateLayoutAndStreams();
}

void MainWindow::singleViewArrowNavigate(int qtKey)
{
    const int n = static_cast<int>(tiles_.size());
    if (n <= 1 || singleIndex_ < 0 || singleIndex_ >= n) {
        return;
    }

    int delta = 0;
    if (qtKey == Qt::Key_Left) {
        delta = -1;
    } else if (qtKey == Qt::Key_Right) {
        delta = 1;
    } else {
        return;
    }

    singleIndex_ = (singleIndex_ + delta + n) % n;
    updateLayoutAndStreams();
}

void MainWindow::rebootCamera(int cameraIndex)
{
    if (cameraIndex < 0 || cameraIndex >= cameras_.size() || cgiClient_ == nullptr) {
        return;
    }

    const CameraConfig& camera = cameras_[cameraIndex];
    if (!camera.rebootEnabled) {
        return;
    }
    if (cgiClient_->isBusy()) {
        QMessageBox::information(this, QStringLiteral("Reboot"),
                                 QStringLiteral("A reboot request is already in progress."));
        return;
    }

    const auto answer = QMessageBox::question(
        this,
        QStringLiteral("Reboot"),
        QStringLiteral("Reboot \"%1\" (%2)?\n\nThe camera will be offline for about 1–2 minutes.")
            .arg(camera.name, camera.host),
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    if (answer != QMessageBox::Yes) {
        return;
    }

    setRebootButtonsEnabled(false);
    if (cameraIndex < tiles_.size() && tiles_[cameraIndex].status != nullptr) {
        tiles_[cameraIndex].status->setText(QStringLiteral("Rebooting…"));
    }
    cgiClient_->reboot(camera);
}

void MainWindow::setRebootButtonsEnabled(bool enabled)
{
    for (int i = 0; i < tiles_.size(); ++i) {
        if (tiles_[i].rebootButton == nullptr) {
            continue;
        }
        const bool show = i < cameras_.size() && cameras_[i].rebootEnabled;
        tiles_[i].rebootButton->setEnabled(enabled && show);
    }
}

void MainWindow::updateRebootButtonsVisibility()
{
    for (int i = 0; i < tiles_.size(); ++i) {
        if (tiles_[i].rebootButton == nullptr) {
            continue;
        }
        const bool show = i < cameras_.size() && cameras_[i].rebootEnabled;
        tiles_[i].rebootButton->setVisible(show);
        tiles_[i].rebootButton->setEnabled(show && (cgiClient_ == nullptr || !cgiClient_->isBusy()));
    }
}

void MainWindow::openSettingsDialog()
{
    struct CameraFields {
        QLineEdit* name = nullptr;
        QLineEdit* host = nullptr;
        QLineEdit* username = nullptr;
        QLineEdit* password = nullptr;
        QLineEdit* mainPath = nullptr;
        QLineEdit* subPath = nullptr;
        QCheckBox* rebootEnabled = nullptr;
    };

    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Camera Settings"));
    dialog.resize(700, 560);

    auto* root = new QVBoxLayout(&dialog);
    QVector<CameraFields> fields;
    fields.reserve(cameras_.size());

    for (int i = 0; i < cameras_.size(); ++i) {
        CameraFields cameraFields;
        auto* group = new QGroupBox(QStringLiteral("Camera %1").arg(i + 1), &dialog);
        auto* form = new QFormLayout(group);

        cameraFields.name = new QLineEdit(cameras_[i].name, group);
        cameraFields.host = new QLineEdit(cameras_[i].host, group);
        cameraFields.username = new QLineEdit(cameras_[i].username, group);
        cameraFields.password = new QLineEdit(cameras_[i].password, group);
        cameraFields.password->setEchoMode(QLineEdit::Normal);
        cameraFields.mainPath = new QLineEdit(cameras_[i].mainPath, group);
        cameraFields.subPath = new QLineEdit(cameras_[i].subPath, group);
        cameraFields.rebootEnabled = new QCheckBox(QStringLiteral("Show Reboot button (web CGI)"), group);
        cameraFields.rebootEnabled->setChecked(cameras_[i].rebootEnabled);
        cameraFields.rebootEnabled->setToolTip(
            QStringLiteral("Turn off for cameras without a web interface (e.g. E1 Pro)."));

        form->addRow(QStringLiteral("Name"), cameraFields.name);
        form->addRow(QStringLiteral("Host"), cameraFields.host);
        form->addRow(QStringLiteral("Username"), cameraFields.username);
        form->addRow(QStringLiteral("Password"), cameraFields.password);
        form->addRow(QStringLiteral("Main path"), cameraFields.mainPath);
        form->addRow(QStringLiteral("Sub path"), cameraFields.subPath);
        form->addRow(QStringLiteral("Reboot"), cameraFields.rebootEnabled);

        root->addWidget(group);
        fields.push_back(cameraFields);
    }

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    root->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    QVector<CameraConfig> updated = cameras_;
    for (int i = 0; i < updated.size(); ++i) {
        updated[i].name = fields[i].name->text().trimmed();
        updated[i].host = fields[i].host->text().trimmed();
        updated[i].username = fields[i].username->text().trimmed();
        updated[i].password = fields[i].password->text();
        updated[i].mainPath = fields[i].mainPath->text().trimmed();
        updated[i].subPath = fields[i].subPath->text().trimmed();
        updated[i].rebootEnabled = fields[i].rebootEnabled->isChecked();
    }

    cameras_ = updated;
    saveCameras(cameras_);

    for (int i = 0; i < tiles_.size() && i < cameras_.size(); ++i) {
        tiles_[i].title->setText(cameras_[i].name);
    }
    updateRebootButtonsVisibility();

    if (singleIndex_ >= cameras_.size()) {
        singleIndex_ = -1;
    }
    updateLayoutAndStreams();
}

void MainWindow::applyGridStretch()
{
    if (singleIndex_ < 0) {
        grid_->setRowStretch(0, 1);
        grid_->setRowStretch(1, 1);
        grid_->setColumnStretch(0, 1);
        grid_->setColumnStretch(1, 1);
        return;
    }
    const int row = singleIndex_ / 2;
    const int col = singleIndex_ % 2;
    grid_->setRowStretch(0, row == 0 ? 1 : 0);
    grid_->setRowStretch(1, row == 1 ? 1 : 0);
    grid_->setColumnStretch(0, col == 0 ? 1 : 0);
    grid_->setColumnStretch(1, col == 1 ? 1 : 0);
}

void MainWindow::updateLayoutAndStreams()
{
    ++layoutEpoch_;

    if (singleIndex_ < 0) {
        for (int i = 0; i < tiles_.size(); ++i) {
            tiles_[i].container->setVisible(true);
            tiles_[i].toggleButton->setText(QStringLiteral("Single"));
            if (tiles_[i].audioButton != nullptr) {
                tiles_[i].audioButton->blockSignals(true);
                tiles_[i].audioButton->setChecked(false);
                tiles_[i].audioButton->setVisible(false);
                tiles_[i].audioButton->blockSignals(false);
            }
        }
    } else {
        for (int i = 0; i < tiles_.size(); ++i) {
            const bool selected = (i == singleIndex_);
            tiles_[i].container->setVisible(selected);
            tiles_[i].toggleButton->setText(
                selected ? QStringLiteral("Back to Grid") : QStringLiteral("Single"));
            if (tiles_[i].audioButton != nullptr) {
                if (!selected) {
                    tiles_[i].audioButton->blockSignals(true);
                    tiles_[i].audioButton->setChecked(false);
                    tiles_[i].audioButton->blockSignals(false);
                }
                tiles_[i].audioButton->setVisible(selected);
            }
        }
    }
    applyGridStretch();

    const int epoch = layoutEpoch_;
    QMetaObject::invokeMethod(
        this,
        [this, epoch]() {
            if (epoch != layoutEpoch_) {
                return;
            }
            startStreamsForCurrentLayout();
        },
        Qt::QueuedConnection);
}

void MainWindow::ensureMainPlayer(int cameraIndex)
{
    if (cameraIndex < 0 || cameraIndex >= tiles_.size()) {
        return;
    }
    auto& tile = tiles_[cameraIndex];
    if (tile.mainPlayer != nullptr || tile.videoHost == nullptr) {
        return;
    }

    auto* overlay = qobject_cast<QGridLayout*>(tile.videoHost->layout());
    if (overlay == nullptr) {
        return;
    }

    tile.mainPlayer = new MpvWidget(tile.videoHost);
    overlay->addWidget(tile.mainPlayer, 0, 0);
    tile.mainPlayer->lower();

    connect(tile.mainPlayer, &MpvWidget::statusChanged, this, [this, cameraIndex](const QString& status) {
        if (cameraIndex < 0 || cameraIndex >= tiles_.size()) {
            return;
        }
        if (singleIndex_ == cameraIndex && tiles_[cameraIndex].showingMain
            && tiles_[cameraIndex].status != nullptr) {
            tiles_[cameraIndex].status->setText(status);
        }
    });
    connect(tile.mainPlayer, &MpvWidget::playbackReady, this, [this, cameraIndex]() {
        if (singleIndex_ == cameraIndex) {
            raiseMainSurface(cameraIndex);
        }
    });
    connect(tile.mainPlayer, &MpvWidget::playbackUnusable, this, [this, cameraIndex]() {
        if (singleIndex_ != cameraIndex) {
            return;
        }
        raiseSubSurface(cameraIndex);
        startExclusiveSub(cameraIndex, layoutEpoch_);
        if (cameraIndex < tiles_.size() && tiles_[cameraIndex].status != nullptr) {
            tiles_[cameraIndex].status->setText(QStringLiteral("Main stream unusable, keeping sub"));
        }
    });
    connect(tile.mainPlayer, &MpvWidget::teardownFinished, this, [this, cameraIndex]() {
        onCameraSessionReleased(cameraIndex);
    }, Qt::QueuedConnection);
}

void MainWindow::raiseSubSurface(int cameraIndex)
{
    if (cameraIndex < 0 || cameraIndex >= tiles_.size()) {
        return;
    }
    auto& tile = tiles_[cameraIndex];
    tile.showingMain = false;
    if (tile.player != nullptr) {
        tile.player->raise();
    }
    if (tile.mainPlayer != nullptr) {
        tile.mainPlayer->lower();
    }
}

void MainWindow::raiseMainSurface(int cameraIndex)
{
    if (cameraIndex < 0 || cameraIndex >= tiles_.size() || singleIndex_ != cameraIndex) {
        return;
    }
    auto& tile = tiles_[cameraIndex];
    if (tile.mainPlayer == nullptr) {
        return;
    }
    tile.showingMain = true;
    tile.mainPlayer->raise();
}

void MainWindow::stopMainPlayer(int cameraIndex)
{
    if (cameraIndex < 0 || cameraIndex >= tiles_.size()) {
        return;
    }
    auto& tile = tiles_[cameraIndex];
    tile.showingMain = false;
    if (tile.player != nullptr) {
        tile.player->raise();
    }
    if (tile.mainPlayer != nullptr) {
        tile.mainPlayer->stop();
        tile.mainPlayer->lower();
        // Do not hide(): QOpenGLWidget hide/show recreates the GL context and
        // used to re-enter initializeGL on a still-live mpv_handle.
    }
}

void MainWindow::startExclusiveSub(int cameraIndex, int epoch)
{
    if (cameraIndex < 0 || cameraIndex >= tiles_.size() || cameraIndex >= cameras_.size()) {
        return;
    }

    const QString url = cameras_[cameraIndex].streamUrl(StreamType::Sub);
    auto playSub = [this, cameraIndex, epoch, url]() {
        if (epoch != layoutEpoch_ || cameraIndex < 0 || cameraIndex >= tiles_.size()) {
            return;
        }
        tiles_[cameraIndex].player->setAudioEnabled(false);
        tiles_[cameraIndex].player->play(url);
    };

    auto& tile = tiles_[cameraIndex];
    if (tile.mainPlayer != nullptr && tile.mainPlayer->hasLiveSession()) {
        tile.pendingPlay = PendingPlay::Sub;
        stopMainPlayer(cameraIndex);
        return;
    }
    tile.pendingPlay = PendingPlay::None;
    raiseSubSurface(cameraIndex);
    playSub();
}

void MainWindow::startExclusiveMain(int cameraIndex, int epoch)
{
    if (cameraIndex < 0 || cameraIndex >= tiles_.size() || cameraIndex >= cameras_.size()) {
        return;
    }

    ensureMainPlayer(cameraIndex);
    auto& tile = tiles_[cameraIndex];
    if (tile.mainPlayer == nullptr) {
        return;
    }

    const QString url = cameras_[cameraIndex].streamUrl(StreamType::Main);
    auto playMain = [this, cameraIndex, epoch, url]() {
        if (epoch != layoutEpoch_ || singleIndex_ != cameraIndex || cameraIndex >= tiles_.size()) {
            return;
        }
        auto& current = tiles_[cameraIndex];
        if (current.mainPlayer == nullptr) {
            return;
        }
        // Keep sub on top until main has a clean I-frame (playbackReady).
        raiseSubSurface(cameraIndex);
        current.mainPlayer->lower();
        current.player->raise();
        current.mainPlayer->setAudioEnabled(
            current.audioButton != nullptr && current.audioButton->isChecked());
        current.mainPlayer->play(url, MpvWidget::StartupHold::UntilCleanFrame);
        current.mainPlayer->update();
    };

    // Keep the sub session running until main is ready so the user does not
    // stare at a stopped widget while the first main GOP is corrupt.
    if (tile.mainPlayer != nullptr && tile.mainPlayer->hasLiveSession()) {
        return;
    }
    tile.pendingPlay = PendingPlay::None;
    playMain();
}

void MainWindow::onCameraSessionReleased(int cameraIndex)
{
    if (cameraIndex < 0 || cameraIndex >= tiles_.size() || cameraIndex >= cameras_.size()) {
        return;
    }
    const PendingPlay pending = tiles_[cameraIndex].pendingPlay;
    tiles_[cameraIndex].pendingPlay = PendingPlay::None;
    const int epoch = layoutEpoch_;
    if (pending == PendingPlay::Main) {
        if (singleIndex_ == cameraIndex) {
            startExclusiveMain(cameraIndex, epoch);
        }
        return;
    }
    if (pending == PendingPlay::Sub) {
        const bool tileVisible = (singleIndex_ < 0 || singleIndex_ == cameraIndex);
        if (tileVisible) {
            startExclusiveSub(cameraIndex, epoch);
        }
    }
}

void MainWindow::startStreamsForCurrentLayout()
{
    const int epoch = layoutEpoch_;

    if (singleIndex_ < 0) {
        for (int i = 0; i < tiles_.size(); ++i) {
            startExclusiveSub(i, epoch);
        }
        return;
    }

    if (singleIndex_ >= tiles_.size() || singleIndex_ >= cameras_.size()) {
        return;
    }

    // Leave other tiles' sub sessions running. Stopping them forced a full
    // RTSP reopen on grid return; Reolink often has no SPS yet → black tiles
    // ("unspecified size"). Hidden widgets only lose the GL context, not RTSP.
    for (int i = 0; i < tiles_.size(); ++i) {
        if (i == singleIndex_ || i >= cameras_.size()) {
            continue;
        }
        stopMainPlayer(i);
    }

    startExclusiveMain(singleIndex_, epoch);
}
