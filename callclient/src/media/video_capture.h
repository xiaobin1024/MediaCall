#ifndef VIDEO_CAPTURE_H
#define VIDEO_CAPTURE_H

#include "media_device.h"
#include <QCamera>
#include <QMediaCaptureSession>
#include <QVideoSink>
#include <QVideoFrame>

class VideoCapture : public MediaDevice
{
    Q_OBJECT
public:
    explicit VideoCapture(QObject* parent = nullptr);
    ~VideoCapture() override;

    bool start() override;
    void stop() override;
    bool isRunning() const override;

    QVideoSink* videoSink() const { return videoSink_; }

signals:
    void frameCaptured(const QVideoFrame& frame);

private:
    QCamera* camera_ = nullptr;
    QMediaCaptureSession* captureSession_ = nullptr;
    QVideoSink* videoSink_ = nullptr;
    bool running_ = false;
};

#endif
