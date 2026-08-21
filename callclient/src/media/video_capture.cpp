#include "video_capture.h"
#include <QMediaDevices>

VideoCapture::VideoCapture(QObject* parent)
    : MediaDevice(parent)
{
}

VideoCapture::~VideoCapture()
{
    stop();
}

bool VideoCapture::start()
{
    if (running_) return true;

    if (QMediaDevices::videoInputs().isEmpty())
        return false;

    camera_ = new QCamera(QMediaDevices::defaultVideoInput(), this);
    captureSession_ = new QMediaCaptureSession(this);
    videoSink_ = new QVideoSink(this);

    captureSession_->setCamera(camera_);
    captureSession_->setVideoSink(videoSink_);

    connect(videoSink_, &QVideoSink::videoFrameChanged,
            this, &VideoCapture::frameCaptured);

    camera_->start();

    // Check camera error status after start
    if (camera_->error() != QCamera::NoError)
    {
        qWarning("Camera start failed: %s", qPrintable(camera_->errorString()));
        stop();
        return false;
    }

    running_ = true;
    return true;
}

void VideoCapture::stop()
{
    if (camera_)
    {
        camera_->stop();
        delete camera_;
        camera_ = nullptr;
    }
    delete captureSession_;
    captureSession_ = nullptr;
    videoSink_ = nullptr;
    running_ = false;
}

bool VideoCapture::isRunning() const
{
    return running_;
}
