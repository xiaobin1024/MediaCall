#include "signaling_server.h"
#include "session.h"
#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <vector>
#include <cstring>

static std::string timestamp()
{
    auto now = std::chrono::system_clock::now();
    auto t = std::chrono::system_clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()) % 1000;
    char buf[32];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", std::localtime(&t));
    std::ostringstream os;
    os << buf << "." << std::setfill('0') << std::setw(3) << ms.count();
    return os.str();
}

#define LOG() std::cout << "[" << timestamp() << "][Server] "

#ifdef _WIN32
    #include <winsock2.h>
#else
    #include <cstring>
#endif

SignalingServer::SignalingServer(const std::string& ip, int port)
    : ip_(ip), port_(port)
{
    SocketUtil::initialize();
}

SignalingServer::~SignalingServer()
{
    stop();
    SocketUtil::cleanup();
}

void SignalingServer::stop()
{
    running_ = false;
}

bool SignalingServer::start()
{
    listenFd_ = SocketUtil::createTcpSocket();
    if (listenFd_ == INVALID_SOCK)
    {
        std::cerr << "[Server] Failed to create socket" << std::endl;
        return false;
    }

    int opt = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&opt), sizeof(opt));

    if (!SocketUtil::bind(listenFd_, ip_, port_))
    {
        std::cerr << "[Server] Failed to bind " << ip_ << ":" << port_ << std::endl;
        SocketUtil::close(listenFd_);
        return false;
    }

    if (!SocketUtil::listen(listenFd_))
    {
        LOG() << "Failed to listen" << std::endl;
        SocketUtil::close(listenFd_);
        return false;
    }

    SocketUtil::setNonBlocking(listenFd_, true);

    // Create UDP discovery port (TCP port + 1)
    int udpPort = port_ + 1;
    udpFd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (udpFd_ != INVALID_SOCK)
    {
        sockaddr_in udpAddr{};
        udpAddr.sin_family = AF_INET;
        udpAddr.sin_port = htons(static_cast<u_short>(udpPort));
        inet_pton(AF_INET, ip_.c_str(), &udpAddr.sin_addr);
        if (::bind(udpFd_, reinterpret_cast<sockaddr*>(&udpAddr), sizeof(udpAddr)) == 0)
            LOG() << "UDP discovery on " << ip_ << ":" << udpPort << std::endl;
        else
            udpFd_ = INVALID_SOCK;
    }

    LOG() << "listening on " << ip_ << ":" << port_ << std::endl;

    running_ = true;
    eventLoop();

    SocketUtil::close(listenFd_);
    if (udpFd_ != INVALID_SOCK) CLOSE_SOCKET(udpFd_);

    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        for (auto& [fd, session] : sessions_)
            SocketUtil::close(fd);
        sessions_.clear();
    }

    std::cout << "[Server] stopped" << std::endl;
    return true;
}

void SignalingServer::eventLoop()
{
    while (running_)
    {
        fd_set readFds;
        FD_ZERO(&readFds);
        FD_SET(listenFd_, &readFds);
        int maxFd = static_cast<int>(listenFd_);

        if (udpFd_ != INVALID_SOCK)
        {
            FD_SET(udpFd_, &readFds);
            if (udpFd_ > maxFd) maxFd = static_cast<int>(udpFd_);
        }

        std::vector<std::pair<int, std::shared_ptr<Session>>> currentSessions;
        {
            std::lock_guard<std::mutex> lock(sessionsMutex_);
            for (auto& [fd, s] : sessions_)
                currentSessions.emplace_back(fd, s);
        }

        for (auto& [fd, session] : currentSessions)
        {
            FD_SET(fd, &readFds);
            if (fd > maxFd) maxFd = fd;
        }

        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 50000;

        int ret = select(maxFd + 1, &readFds, nullptr, nullptr, &tv);
        if (!running_) break;
        if (ret < 0)
        {
            std::cerr << "[Server] select error: errno=" << GET_ERR() << std::endl;
            continue;
        }

        if (ret > 0 && FD_ISSET(listenFd_, &readFds))
            handleAccept();

        if (ret > 0 && udpFd_ != INVALID_SOCK && FD_ISSET(udpFd_, &readFds))
            handleUdpRead();

        for (auto& [fd, session] : currentSessions)
        {
            if (FD_ISSET(fd, &readFds))
                handleRead(fd, session.get());
        }

        pumpSessionWrites();
    }
}

void SignalingServer::pumpSessionWrites()
{
    std::vector<std::pair<int, std::shared_ptr<Session>>> allSessions;
    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        for (auto& [fd, s] : sessions_)
            allSessions.emplace_back(fd, s);
    }
    for (auto& [fd, s] : allSessions)
    {
        if (!s->flushWrite())
        {
            std::cout << "[Server] broken pipe, removing session " << fd << std::endl;
            removeSession(fd);
        }
    }
}

void SignalingServer::handleUdpRead()
{
    sockaddr_in clientAddr{};
    socklen_t addrLen = sizeof(clientAddr);
    // 中继媒体包 = 8B 中继头 + 12B RTP头 + 至多 1200B 分片 ≈ 1220B，
    // 缓冲必须足够大，否则大包会被截断（旧 64B 导致媒体包被截成 43B）。
    char buf[4096];
    int n = recvfrom(udpFd_, buf, sizeof(buf) - 1, 0,
                     reinterpret_cast<sockaddr*>(&clientAddr), &addrLen);
    if (n <= 0) return;
    buf[n] = '\0';

    // Relay media: 8-byte header starting with RELAY_MAGIC
    if (n >= RELAY_HEADER_SIZE &&
        (static_cast<unsigned char>(buf[0]) == ((RELAY_MAGIC >> 8) & 0xff)) &&
        (static_cast<unsigned char>(buf[1]) == (RELAY_MAGIC & 0xff)))
    {
        uint32_t relayId = (static_cast<unsigned char>(buf[4]) << 24)
                         | (static_cast<unsigned char>(buf[5]) << 16)
                         | (static_cast<unsigned char>(buf[6]) << 8)
                         | static_cast<unsigned char>(buf[7]);
        handleRelayDatagram(clientAddr, buf + RELAY_HEADER_SIZE,
                            n - RELAY_HEADER_SIZE, relayId);
        return;
    }

    char ipBuf[64] = {};
    inet_ntop(AF_INET, &clientAddr.sin_addr, ipBuf, sizeof(ipBuf));
    int port = ntohs(clientAddr.sin_port);
    LOG() << "UDP probe from " << ipBuf << ":" << port << std::endl;

    // Notify the corresponding session via TCP signaling
    std::string clientIp(ipBuf);
    std::string portMsg = "{\"type\":\"port_discovered\",\"port\":"
                        + std::to_string(port) + "}\n";
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        for (auto& [fd, s] : sessions_)
        {
            if (s->peerIp() == clientIp)
            {
                LOG() << "  port_discovered -> " << (s->username().empty() ? "?" : s->username())
                      << " (" << clientIp << ":" << port << ")" << std::endl;
                s->send(portMsg);
                found = true;
                break;
            }
        }
    }
    if (!found)
        LOG() << "  no matching session for probe" << std::endl;
}

void SignalingServer::handleRelayDatagram(const sockaddr_in& from,
                                          const char* data, int len,
                                          uint32_t relayId)
{
    sockaddr_in* target = nullptr;
    {
        std::lock_guard<std::mutex> lock(bindingsMutex_);
        auto it = bindings_.find(relayId);
        if (it == bindings_.end())
        {
            LOG() << "relay: unknown relayId " << relayId << " (len=" << len << ")" << std::endl;
            return;
        }
        RelayBinding& b = it->second;

        bool fromA = b.learnedA && b.addrA.sin_addr.s_addr == from.sin_addr.s_addr
                                 && b.addrA.sin_port == from.sin_port;
        bool fromB = b.learnedB && b.addrB.sin_addr.s_addr == from.sin_addr.s_addr
                                 && b.addrB.sin_port == from.sin_port;

        if (!fromA && !fromB)
        {
            // Learn a new endpoint into the first free slot
            if (!b.learnedA)
            {
                b.addrA = from;
                b.learnedA = true;
                LOG() << "relay " << relayId << ": learned endpoint A" << std::endl;
                fromA = true;
            }
            else if (!b.learnedB)
            {
                b.addrB = from;
                b.learnedB = true;
                LOG() << "relay " << relayId << ": learned endpoint B" << std::endl;
                fromB = true;
            }
            else
            {
                LOG() << "relay " << relayId << ": packet from unknown endpoint, dropped" << std::endl;
                return;
            }
        }

        if (fromA && b.learnedB)
            target = &b.addrB;
        else if (fromB && b.learnedA)
            target = &b.addrA;
    }

    if (target)
        ::sendto(udpFd_, data, len, 0,
                 reinterpret_cast<sockaddr*>(target), sizeof(*target));
}

void SignalingServer::sendRelayInfo(const std::string& user, uint32_t relayId)
{
    std::string msg = "{\"type\":\"relay_info\",\"relayId\":" + std::to_string(relayId) + "}\n";
    forwardTo(user, msg);
}

uint32_t SignalingServer::registerBinding(const std::string& userA,
                                          const std::string& userB)
{
    std::lock_guard<std::mutex> lock(bindingsMutex_);
    uint32_t relayId = nextRelayId_++;
    bindings_[relayId] = RelayBinding{};
    userRelayId_[userA] = relayId;
    userRelayId_[userB] = relayId;
    LOG() << "relay: registered binding " << relayId << " for "
          << userA << " <-> " << userB << std::endl;
    return relayId;
}

void SignalingServer::removeUserBindings(const std::string& username)
{
    std::lock_guard<std::mutex> lock(bindingsMutex_);
    auto it = userRelayId_.find(username);
    if (it == userRelayId_.end()) return;
    uint32_t relayId = it->second;
    userRelayId_.erase(it);

    // erase every other user mapping pointing to the same binding
    for (auto m = userRelayId_.begin(); m != userRelayId_.end();)
    {
        if (m->second == relayId)
            m = userRelayId_.erase(m);
        else
            ++m;
    }
    bindings_.erase(relayId);
    LOG() << "relay: removed binding " << relayId << " (user " << username << ")" << std::endl;
}

void SignalingServer::handleAccept()
{
    std::string clientIp;
    int clientPort;
    socket_t clientFd = SocketUtil::accept(listenFd_, &clientIp, &clientPort);
    if (clientFd == INVALID_SOCK)
    {
        std::cerr << "[Server] accept failed: errno=" << GET_ERR() << std::endl;
        return;
    }

    SocketUtil::setNonBlocking(clientFd, true);

    auto session = std::make_shared<Session>(clientFd, *this, clientIp, clientPort);
    int total;
    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        sessions_[clientFd] = session;
        total = static_cast<int>(sessions_.size());
    }

    LOG() << "new connection from " << clientIp << ":" << clientPort
          << ", total=" << total << std::endl;
}

void SignalingServer::handleRead(int fd, Session* session)
{
    char buf[4096];
    int n = recv(fd, buf, sizeof(buf) - 1, 0);

    if (n <= 0)
    {
        auto name = session->username();
        LOG() << (name.empty() ? "anonymous" : name) << " (" << session->peerIp()
              << ") disconnected" << std::endl;
        removeSession(fd);
        return;
    }

    buf[n] = '\0';
    session->feed(buf, n);
}

void SignalingServer::broadcastUserList()
{
    std::vector<std::shared_ptr<Session>> targets;
    std::string msg;

    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        msg = "{\"type\":\"user_list\",\"users\":[";
        bool first = true;
        for (auto& [fd, s] : sessions_)
        {
            auto name = s->username();
            if (name.empty()) continue;
            if (!first) msg += ",";
            msg += "\"" + name + "\"";
            first = false;
            targets.push_back(s);
        }
        msg += "]}\n";
    }

    for (auto& s : targets)
        s->send(msg);
}

bool SignalingServer::forwardTo(const std::string& target, const std::string& msg)
{
    std::lock_guard<std::mutex> lock(sessionsMutex_);
    for (auto& [fd, s] : sessions_)
    {
        if (s->username() == target)
        {
            s->send(msg);
            return true;
        }
    }
    return false;
}

std::string SignalingServer::getSessionIp(const std::string& username)
{
    std::lock_guard<std::mutex> lock(sessionsMutex_);
    for (auto& [fd, s] : sessions_)
    {
        if (s->username() == username)
            return s->peerIp();
    }
    return {};
}

void SignalingServer::removeSession(int fd)
{
    std::string name;
    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        auto it = sessions_.find(fd);
        if (it == sessions_.end()) return;
        name = it->second->username();
        sessions_.erase(it);
    }

    SocketUtil::close(fd);

    if (!name.empty())
    {
        removeUserBindings(name);
        broadcastUserList();
    }
}
