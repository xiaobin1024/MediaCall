#include "signaling_server.h"
#include <iostream>
#include <csignal>
#include <cstdlib>

static SignalingServer* g_server = nullptr;

#ifdef _WIN32
#include <windows.h>
BOOL WINAPI consoleHandler(DWORD dwType)
{
    if (dwType == CTRL_C_EVENT || dwType == CTRL_BREAK_EVENT)
    {
        std::cout << "[Server] Ctrl+C, shutting down..." << std::endl;
        if (g_server)
            g_server->running_ = false;
        return TRUE;
    }
    return FALSE;
}
#else
extern "C" void handleSignal(int sig)
{
    std::cout << "[Server] signal " << sig << ", shutting down..." << std::endl;
    if (g_server)
        g_server->running_ = false;
}
#endif

int main(int argc, const char* argv[])
{
    if (argc < 3)
    {
        std::cerr << "Usage: " << argv[0] << " IP port" << std::endl;
        return -1;
    }

#ifdef _WIN32
    SetConsoleCtrlHandler(consoleHandler, TRUE);
#else
    signal(SIGPIPE, SIG_IGN);

    struct sigaction sa;
    sa.sa_handler = handleSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
#endif

    try
    {
        SignalingServer server(argv[1], atoi(argv[2]));
        g_server = &server;
        server.start();
        g_server = nullptr;
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << std::endl;
        return -1;
    }

    return 0;
}