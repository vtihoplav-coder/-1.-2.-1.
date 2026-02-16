#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <iostream>
#include <string>
#include <thread>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <fstream>
#include <sstream>
#include <algorithm>

#pragma comment(lib, "ws2_32.lib")

static std::mutex g_mutex;
static std::unordered_map<SOCKET, std::string> g_sockToName;
static std::unordered_map<std::string, SOCKET> g_nameToSock;
static bool g_running = true;

static std::string nowTime() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    sprintf_s(buf, "%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

static bool sendAll(SOCKET s, const char* data, int len) {
    int sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, len - sent, 0);
        if (n == SOCKET_ERROR) return false;
        sent += n;
    }
    return true;
}

static bool sendLine(SOCKET s, const std::string& line) {
    std::string out = line;
    if (out.empty() || out.back() != '\n') out.push_back('\n');
    return sendAll(s, out.c_str(), (int)out.size());
}

// Read a '\n'-terminated line (without '\n'). Returns false on disconnect/error.
static bool recvLine(SOCKET s, std::string& out) {
    out.clear();
    char c;
    while (true) {
        int n = recv(s, &c, 1, 0);
        if (n == 0) return false;          // graceful close
        if (n == SOCKET_ERROR) return false;
        if (c == '\r') continue;
        if (c == '\n') break;
        out.push_back(c);
        if (out.size() > 65536) return false; // sanity
    }
    return true;
}

static bool recvExact(SOCKET s, std::vector<char>& buf, int size) {
    buf.assign(size, 0);
    int got = 0;
    while (got < size) {
        int n = recv(s, buf.data() + got, size - got, 0);
        if (n == 0) return false;
        if (n == SOCKET_ERROR) return false;
        got += n;
    }
    return true;
}

static std::string buildUserListLine() {
    std::lock_guard<std::mutex> lk(g_mutex);
    std::string line = "#";
    bool first = true;
    for (const auto& kv : g_nameToSock) {
        if (!first) line += ";";
        line += kv.first;
        first = false;
    }
    // trailing ';' not required
    return line;
}

static void broadcastUserList() {
    std::string listLine = buildUserListLine();
    std::vector<SOCKET> sockets;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        sockets.reserve(g_sockToName.size());
        for (const auto& kv : g_sockToName) sockets.push_back(kv.first);
    }
    for (SOCKET s : sockets) {
        sendLine(s, listLine);
    }
}

static void broadcastText(const std::string& sender, const std::string& msg) {
    std::string line = sender + "~" + msg;
    std::vector<SOCKET> sockets;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        sockets.reserve(g_sockToName.size());
        for (const auto& kv : g_sockToName) sockets.push_back(kv.first);
    }
    for (SOCKET s : sockets) {
        sendLine(s, line);
    }
}

static void sendToOne(const std::string& recipient, const std::string& sender, const std::string& msg) {
    SOCKET target = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_nameToSock.find(recipient);
        if (it != g_nameToSock.end()) target = it->second;
    }
    if (target != INVALID_SOCKET) {
        sendLine(target, sender + "~" + msg);
    }
}

static bool parseFileHeader(const std::string& msg, int& size, std::string& filename) {
    // msg: %<size>&<filename>
    if (msg.size() < 3 || msg[0] != '%') return false;
    auto amp = msg.find('&');
    if (amp == std::string::npos) return false;
    std::string sSize = msg.substr(1, amp - 1);
    std::string sFile = msg.substr(amp + 1);
    try {
        size = std::stoi(sSize);
    } catch (...) {
        return false;
    }
    if (size < 0 || size > 50 * 1024 * 1024) return false; // 50MB safety
    filename = sFile.empty() ? "file.bin" : sFile;
    // strip path
    auto pos = filename.find_last_of("\\/");
    if (pos != std::string::npos) filename = filename.substr(pos + 1);
    // sanitize
    for (char& ch : filename) {
        if (ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') ch = '_';
    }
    return true;
}

static void relayFileAll(const std::string& sender, const std::string& headerMsg, const std::vector<char>& data) {
    std::string line = sender + "~" + headerMsg;
    std::vector<SOCKET> sockets;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        for (const auto& kv : g_sockToName) sockets.push_back(kv.first);
    }
    for (SOCKET s : sockets) {
        if (!sendLine(s, line)) continue;
        sendAll(s, data.data(), (int)data.size());
    }
}

static void relayFileOne(const std::string& recipient, const std::string& sender, const std::string& headerMsg, const std::vector<char>& data) {
    SOCKET target = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_nameToSock.find(recipient);
        if (it != g_nameToSock.end()) target = it->second;
    }
    if (target != INVALID_SOCKET) {
        if (sendLine(target, sender + "~" + headerMsg)) {
            sendAll(target, data.data(), (int)data.size());
        }
    }
}

static void removeClient(SOCKET s) {
    std::string name;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_sockToName.find(s);
        if (it != g_sockToName.end()) {
            name = it->second;
            g_sockToName.erase(it);
        }
        if (!name.empty()) {
            g_nameToSock.erase(name);
        }
    }
    if (!name.empty()) {
        std::cout << "[" << nowTime() << "] Disconnect: " << name << "\n";
        broadcastUserList();
    }
    closesocket(s);
}

static void clientWorker(SOCKET s) {
    std::string line;
    while (g_running && recvLine(s, line)) {
        if (line.empty()) continue;

        // Registration: #nickname
        if (line[0] == '#') {
            std::string nickname = line.substr(1);
            nickname.erase(nickname.begin(), std::find_if(nickname.begin(), nickname.end(), [](unsigned char ch){ return !std::isspace(ch); }));
            nickname.erase(std::find_if(nickname.rbegin(), nickname.rend(), [](unsigned char ch){ return !std::isspace(ch); }).base(), nickname.end());
            if (nickname.empty()) continue;

            {
                std::lock_guard<std::mutex> lk(g_mutex);
                // If nickname already exists, append suffix
                std::string base = nickname;
                int n = 2;
                while (g_nameToSock.count(nickname)) {
                    nickname = base + "_" + std::to_string(n++);
                }
                g_sockToName[s] = nickname;
                g_nameToSock[nickname] = s;
            }
            std::cout << "[" << nowTime() << "] Join: " << g_sockToName[s] << "\n";
            broadcastUserList();
            continue;
        }

        // Message: <Recipient>#<Sender>~<Msg>
        auto posHash = line.find('#');
        auto posTilde = line.find('~');
        if (posHash == std::string::npos || posTilde == std::string::npos || posHash > posTilde) {
            continue;
        }
        std::string recipient = line.substr(0, posHash);
        std::string sender = line.substr(posHash + 1, posTilde - posHash - 1);
        std::string msg = line.substr(posTilde + 1);

        if (msg.empty()) continue;

        // File transfer header?
        if (!msg.empty() && msg[0] == '%') {
            int size = 0;
            std::string filename;
            if (!parseFileHeader(msg, size, filename)) continue;

            std::vector<char> data;
            if (!recvExact(s, data, size)) break;

            // Save on server (optional)
            {
                std::ofstream f("server_received_" + filename, std::ios::binary);
                f.write(data.data(), data.size());
            }

            std::cout << "[" << nowTime() << "] <" << sender << "> file: " << filename << " (" << size << " bytes) -> " << recipient << "\n";

            if (recipient == "All") {
                relayFileAll(sender, msg, data);
            } else {
                relayFileOne(recipient, sender, msg, data);
            }
            continue;
        }

        if (recipient == "All") {
            std::cout << "[" << nowTime() << "] <" << sender << "> " << msg << "\n";
            broadcastText(sender, msg);
        } else {
            std::cout << "[" << nowTime() << "] <" << sender << " -> " << recipient << "> " << msg << "\n";
            sendToOne(recipient, sender, msg);
        }
    }

    removeClient(s);
}

int main() {
    std::cout << "ChatServer (TCP, WinSock2)\n";
    std::cout << "Port (default 5000): ";
    std::string portStr;
    std::getline(std::cin, portStr);
    int port = 5000;
    if (!portStr.empty()) {
        try { port = std::stoi(portStr); } catch (...) { port = 5000; }
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }

    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock == INVALID_SOCKET) {
        std::cerr << "socket() failed\n";
        WSACleanup();
        return 1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((u_short)port);

    if (bind(listenSock, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        std::cerr << "bind() failed\n";
        closesocket(listenSock);
        WSACleanup();
        return 1;
    }

    if (listen(listenSock, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "listen() failed\n";
        closesocket(listenSock);
        WSACleanup();
        return 1;
    }

    std::cout << "[" << nowTime() << "] Server started on port " << port << "\n";
    std::cout << "Press Ctrl+C to stop.\n";

    while (g_running) {
        sockaddr_in clientAddr{};
        int clientLen = sizeof(clientAddr);
        SOCKET clientSock = accept(listenSock, (sockaddr*)&clientAddr, &clientLen);
        if (clientSock == INVALID_SOCKET) {
            std::cerr << "accept() failed\n";
            break;
        }

        // set TCP_NODELAY (optional)
        BOOL flag = TRUE;
        setsockopt(clientSock, IPPROTO_TCP, TCP_NODELAY, (const char*)&flag, sizeof(flag));

        std::thread(clientWorker, clientSock).detach();
    }

    closesocket(listenSock);
    WSACleanup();
    return 0;
}
