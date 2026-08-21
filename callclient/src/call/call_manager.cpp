#include "call_manager.h"
#include "signaling/signaling_client.h"
#include "transport/rtp_session.h"
#include "media/audio_capture.h"
#include "media/audio_playback.h"
#include "media/video_capture.h"
#include "media/video_render.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QNetworkInterface>
#include <QRandomGenerator>
#include <QUdpSocket>
#include <QTimer>
#include <QUrl>

CallManager& CallManager::instance()
{
    static CallManager inst;
    return inst;
}

CallManager::CallManager(QObject* parent)
    : QObject(parent)
{
}

CallManager::~CallManager()
{
    shutdown();
}

void CallManager::init(const QString& serverIp, quint16 serverPort,
                       const QString& localSdp)
{
    serverIp_ = serverIp;
    serverPort_ = serverPort;
    localSdp_ = localSdp;

    signaling_ = new SignalingClient(this);

    connect(signaling_, &SignalingClient::loginSuccess,
            this, &CallManager::loginSuccess);
    connect(signaling_, &SignalingClient::loginFailed,
            this, &CallManager::loginFailed);
    connect(signaling_, &SignalingClient::userListUpdated,
            this, &CallManager::userListUpdated);

    connect(signaling_, &SignalingClient::callOfferReceived,
            this, [this](const QString& from, const QString& sdp)
    {
        if (inCall_) return;
        currentPeer_ = from;
        int colon = sdp.lastIndexOf(':');
        QHostAddress addr;
        quint16 port = 0;
        if (colon >= 0)
        {
            addr = QHostAddress(sdp.left(colon));
            port = sdp.mid(colon + 1).toUShort();
        }
        pendingRemoteAddr_ = addr;
        pendingRemotePort_ = port;

        // 在弹出来电弹窗前就先创建媒体 + 发 UDP 探针
        if (!rtpSession_)
            setupMedia();
        if (rtpSession_)
        {
            lastDiscoveredPort_ = 0;
            rtpSession_->sendUdpProbe(QHostAddress(serverIp_), serverPort_ + 1);
            qDebug() << "[CM] early probe sent for" << from
                     << "localPort=" << rtpSession_->localPort();

            // 方案1：尽快拿到自己的公网端口并发"早回答"给主叫方，
            // 让主叫方无需等待 answer 就能反向打洞（双端同时打洞）。
            QElapsedTimer t;
            t.start();
            while (lastDiscoveredPort_ == 0 && t.elapsed() < 2000)
            {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
                signaling_->processPendingData();
            }
            if (lastDiscoveredPort_ != 0)
            {
                signaling_->sendCallEarly(from, QString("%1:%2")
                    .arg(lastDiscoveredPort_).arg(rtpSession_->localPort()),
                    localLanIp());
                qDebug() << "[CM] early sdp sent to" << from;
            }
        }

        // 弹出来电提醒（阻塞，等待用户点"接受"）
        emit incomingCall(from);
    });

    connect(signaling_, &SignalingClient::callEarlyReceived,
            this, [this](const QString& from, const QString& sdp)
    {
        if (from != currentPeer_) return;
        if (!rtpSession_) return;
        int colon = sdp.lastIndexOf(':');
        if (colon < 0) return;
        QHostAddress addr(sdp.left(colon));
        quint16 port = sdp.mid(colon + 1).toUShort();
        if (addr.isNull() || port == 0) return;

        // 方案1：主叫方拿到被叫方地址后立即反向打洞，不等 answer
        rtpSession_->setRemotePeer(addr, port);
        earlyPunched_ = true;
        qDebug() << "[CM] early punch to" << addr.toString() << port;
    });

    connect(signaling_, &SignalingClient::relayInfoReceived,
            this, [this](quint32 relayId)
    {
        relayId_ = relayId;
        relayServerAddr_ = QHostAddress(serverIp_);
        relayServerPort_ = serverPort_ + 1;
        if (rtpSession_)
            rtpSession_->setRelayConfig(relayServerAddr_, relayServerPort_, relayId_);
        qDebug() << "[CM] relay id" << relayId << "via" << relayServerAddr_.toString()
                 << relayServerPort_;

        // 中继信息可能在 startMedia 之后才到（主叫侧），到了就立刻启用中继
        if (inCall_)
            enableRelay();
    });

    connect(signaling_, &SignalingClient::callAnswerReceived,
            this, [this](const QString& from, const QString& sdp)
    {
        Q_UNUSED(from)
        int colon = sdp.lastIndexOf(':');
        if (colon < 0) return;
        QHostAddress addr(sdp.left(colon));
        quint16 port = sdp.mid(colon + 1).toUShort();
        if (addr.isNull() || port == 0) return;
        if (rtpSession_)
        {
            rtpSession_->setRemotePeer(addr, port);
            startMedia();
            emit callConnected();
        }
    });

    connect(signaling_, &SignalingClient::callEnded,
            this, [this](const QString& from)
    {
        Q_UNUSED(from)
        if (inCall_)
        {
            stopMedia();
            teardownMedia();
            currentPeer_.clear();
            inCall_ = false;
            emit callDisconnected();
        }
    });

    connect(signaling_, &SignalingClient::callError,
            this, &CallManager::callError);

    connect(signaling_, &SignalingClient::portDiscovered,
            this, [this](quint16 port)
    {
        qDebug() << "[CM] portDiscovered signal: LDP set to" << port;
        lastDiscoveredPort_ = port;
    });

    signaling_->connectToServer(serverIp, serverPort);
}

void CallManager::shutdown()
{
    hangUp();
    if (signaling_)
    {
        signaling_->disconnectFromServer();
        signaling_->deleteLater();
        signaling_ = nullptr;
    }
    teardownMedia();
}

void CallManager::login(const QString& username)
{
    myUsername_ = username;
    signaling_->login(username);
}

void CallManager::logout()
{
    hangUp();
    signaling_->logout();
    myUsername_.clear();
}

void CallManager::call(const QString& target)
{
    if (inCall_)
    {
        emit callError("Already in a call");
        return;
    }
    currentPeer_ = target;
    setupMedia();

    quint16 localPort = rtpSession_->localPort();
    lastDiscoveredPort_ = 0;

    rtpSession_->sendUdpProbe(QHostAddress(serverIp_), serverPort_ + 1);

    qDebug() << "[CM] call: probe sent, waiting 2s, LDP=" << lastDiscoveredPort_;

    QElapsedTimer timer;
    timer.start();
    while (lastDiscoveredPort_ == 0 && timer.elapsed() < 2000)
    {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        signaling_->processPendingData();
    }

    quint16 pubPort = lastDiscoveredPort_;
    QString lanIp = localLanIp();
    qDebug() << "[CM] call: loop done, pubPort=" << pubPort
             << "localPort=" << localPort << "lanIp=" << lanIp;
    QString sdp = QString("%1:%2").arg(pubPort).arg(localPort);
    signaling_->sendCallOffer(target, sdp, lanIp);
}

void CallManager::acceptCall()
{
    if (inCall_) return;
    if (!rtpSession_)
        setupMedia();

    quint16 localPort = rtpSession_ ? rtpSession_->localPort() : 0;

    qDebug() << "[CM] acceptCall: start, LDP=" << lastDiscoveredPort_
             << "localPort=" << localPort;

    // 如果端口还未发现，等待（有早发探针通常不会发生）
    if (lastDiscoveredPort_ == 0 && rtpSession_)
    {
        rtpSession_->sendUdpProbe(QHostAddress(serverIp_), serverPort_ + 1);
        QElapsedTimer timer;
        timer.start();
        while (lastDiscoveredPort_ == 0 && timer.elapsed() < 2000)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            signaling_->processPendingData();
        }
        qDebug() << "[CM] acceptCall: fallback wait done, LDP=" << lastDiscoveredPort_;
    }

    startMedia();

    quint16 pubPort = lastDiscoveredPort_;
    QString lanIp = localLanIp();
    qDebug() << "[CM] acceptCall: final, pubPort=" << pubPort
             << "localPort=" << localPort << "lanIp=" << lanIp;
    QString sdp = QString("%1:%2").arg(pubPort).arg(localPort);
    signaling_->sendCallAnswer(currentPeer_, sdp, lanIp);
    emit callConnected();
}

void CallManager::setMuted(bool muted)
{
    if (rtpSession_)
        rtpSession_->setMuted(muted);
}

void CallManager::hangUp()
{
    if (!inCall_) return;
    if (!currentPeer_.isEmpty())
        signaling_->sendHangUp(currentPeer_);
    stopMedia();
    teardownMedia();
    currentPeer_.clear();
    inCall_ = false;
    emit callDisconnected();
}

void CallManager::setupMedia()
{
    if (rtpSession_)
    {
        if (pendingRemotePort_ != 0)
        {
            rtpSession_->setRemotePeer(pendingRemoteAddr_, pendingRemotePort_);
            pendingRemoteAddr_ = QHostAddress();
            pendingRemotePort_ = 0;
        }
        return;
    }

    uint32_t ssrc = QRandomGenerator::global()->bounded(UINT32_MAX);

    rtpSession_ = new RtpSession(this);
    rtpSession_->setSsrc(ssrc);
    rtpSession_->start(0);

    connect(rtpSession_, &RtpSession::remoteMediaReceived,
            this, &CallManager::disarmRelayFallback);
    if (relayId_ != 0)
        rtpSession_->setRelayConfig(relayServerAddr_, relayServerPort_, relayId_);

    audioCapture_ = new AudioCapture(this);
    audioPlayback_ = new AudioPlayback(this);
    videoCapture_ = new VideoCapture(this);
    videoRender_ = new VideoRender(this);

    rtpSession_->setAudioCapture(audioCapture_);
    rtpSession_->setAudioPlayback(audioPlayback_);
    rtpSession_->setVideoCapture(videoCapture_);
    rtpSession_->setVideoRender(videoRender_);

    if (pendingRemotePort_ != 0)
    {
        rtpSession_->setRemotePeer(pendingRemoteAddr_, pendingRemotePort_);
        pendingRemoteAddr_ = QHostAddress();
        pendingRemotePort_ = 0;
    }
}

void CallManager::teardownMedia()
{
    disarmRelayFallback();
    relayEnabled_ = false;
    relayId_ = 0;
    earlyPunched_ = false;
    delete rtpSession_;
    rtpSession_ = nullptr;
    delete audioCapture_;
    audioCapture_ = nullptr;
    delete audioPlayback_;
    audioPlayback_ = nullptr;
    delete videoCapture_;
    videoCapture_ = nullptr;
    delete videoRender_;
    videoRender_ = nullptr;
}

void CallManager::startMedia()
{
    if (audioCapture_) audioCapture_->start();
    if (audioPlayback_) audioPlayback_->start();
    if (videoCapture_) videoCapture_->start();
    if (videoRender_) videoRender_->start();
    inCall_ = true;

    // 方案2：接通即默认走服务器中继，保证任何 NAT 下都能通。
    // 中继信息未到时先走直连，等 relay_info 到达后由 enableRelay() 立即切中继。
    if (relayId_ != 0)
        enableRelay();
    else if (!relayEnabled_)
        armRelayFallback();
}

void CallManager::stopMedia()
{
    disarmRelayFallback();
    if (audioCapture_) audioCapture_->stop();
    if (audioPlayback_) audioPlayback_->stop();
    if (videoCapture_) videoCapture_->stop();
    if (videoRender_) videoRender_->stop();
    inCall_ = false;
}

void CallManager::armRelayFallback()
{
    if (!relayFallbackTimer_)
    {
        relayFallbackTimer_ = new QTimer(this);
        relayFallbackTimer_->setSingleShot(true);
        relayFallbackTimer_->setInterval(4000);
        connect(relayFallbackTimer_, &QTimer::timeout,
                this, &CallManager::onRelayFallbackTimeout);
    }
    relayFallbackTimer_->start();
}

void CallManager::disarmRelayFallback()
{
    if (relayFallbackTimer_)
        relayFallbackTimer_->stop();
}

void CallManager::onRelayFallbackTimeout()
{
    if (relayEnabled_) return;
    if (!rtpSession_) return;

    if (relayId_ == 0)
    {
        qDebug() << "[CM] relay fallback retry: relay id not ready";
        armRelayFallback();
        return;
    }

    enableRelay();
}

void CallManager::enableRelay()
{
    if (relayEnabled_) return;
    if (relayId_ == 0)
    {
        qDebug() << "[CM] relay skipped: no relay id yet";
        return;
    }
    if (!rtpSession_) return;

    relayEnabled_ = true;
    rtpSession_->setRelayMode(true);
    // 立即发一个空负载中继包，让服务器学到本端端点，双向即可对发
    rtpSession_->sendRelayHello();
    qDebug() << "[CM] relay mode active (default transport)";
}

QString CallManager::localLanIp()
{
    if (!lanIpCache_.isEmpty())
        return lanIpCache_;

    // 方案1：向服务器"连接"一个 UDP socket，让内核选出站网卡 IP（真实内网 IP）
    QUdpSocket s;
    s.connectToHost(QHostAddress(serverIp_), serverPort_);
    if (s.waitForConnected(100))
    {
        const QHostAddress addr = s.localAddress();
        if (!addr.isNull() && addr != QHostAddress(QHostAddress::AnyIPv4))
            lanIpCache_ = addr.toString();
    }

    // 方案2：兜底，枚举网卡挑第一个非回环 IPv4
    if (lanIpCache_.isEmpty())
    {
        const auto addrs = QNetworkInterface::allAddresses();
        for (const QHostAddress& a : addrs)
        {
            if (!a.isLoopback() && a.protocol() == QAbstractSocket::IPv4Protocol)
            {
                lanIpCache_ = a.toString();
                break;
            }
        }
    }

    qDebug() << "[CM] local lan ip =" << lanIpCache_;
    return lanIpCache_;
}
