#pragma once

#include "CameraConfig.h"

#include <QMainWindow>
#include <QVector>

class MpvWidget;
class ReolinkCgiClient;
class QGridLayout;
class QPushButton;
class QLabel;
class QWidget;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);

private:
    enum class PendingPlay {
        None,
        Sub,
        Main
    };

    struct Tile {
        QWidget* container = nullptr;
        QWidget* videoHost = nullptr;
        QLabel* title = nullptr;
        QLabel* status = nullptr;
        MpvWidget* player = nullptr;
        MpvWidget* mainPlayer = nullptr;
        QPushButton* toggleButton = nullptr;
        QPushButton* audioButton = nullptr;
        QPushButton* rebootButton = nullptr;
        bool showingMain = false;
        PendingPlay pendingPlay = PendingPlay::None;
    };

    QVector<CameraConfig> loadCameras();
    void saveCameras(const QVector<CameraConfig>& cameras);
    void buildUi();
    void updateLayoutAndStreams();
    void applyGridStretch();
    void startStreamsForCurrentLayout();
    void startExclusiveSub(int cameraIndex, int epoch);
    void startExclusiveMain(int cameraIndex, int epoch);
    void onCameraSessionReleased(int cameraIndex);
    void ensureMainPlayer(int cameraIndex);
    void raiseSubSurface(int cameraIndex);
    void raiseMainSurface(int cameraIndex);
    void stopMainPlayer(int cameraIndex);
    void toggleSingleView(int cameraIndex);
    void singleViewArrowNavigate(int qtKey);
    void openSettingsDialog();
    void rebootCamera(int cameraIndex);
    void setRebootButtonsEnabled(bool enabled);
    void updateRebootButtonsVisibility();

    QVector<CameraConfig> cameras_;
    QVector<Tile> tiles_;
    ReolinkCgiClient* cgiClient_ = nullptr;

    QWidget* central_ = nullptr;
    QGridLayout* grid_ = nullptr;
    int singleIndex_ = -1;
    int layoutEpoch_ = 0;
};
