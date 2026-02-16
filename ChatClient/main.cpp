#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <iostream>
#include <string>
#include <thread>
#include <mutex>
#include <vector>
#include <fstream>
#include <sstream>
#include <algorithm>

#pragma comment(lib, "ws2_32.lib")

static std::mutex g_mutex;
static bool g_running = true;
static SOCKET g_sock = INVALID_SOCKET;
static std::string g_nickname;
static std::vector<std::string> g_users;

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

static bool recvLine(SOCKET s, std::string& out) {
    out.clear();
    char c;
    while (true) {
        int n = recv(s, &c, 1, 0);
        if (n == 0) return false;
        if (n == SOCKET_ERROR) return false;
        if (c == '\r') continue;
        if (c == '\n') break;
        out.push_back(c);
        if (out.size() > 65536) return false;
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

static std::vector<std::string> split(const std::string& s, char delim) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : s) {
        if (ch == delim) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static std::string basenameOnly(const std::string& path) {
    size_t pos = path.find_last_of("\\/");
    if (pos == std::string::npos) return path;
    return path.substr(pos + 1);
}

static bool parseFileHeader(const std::string& msg, int& size, std::string& filename) {
    // msg: %<size>&<filename>
    if (msg.size() < 3 || msg[0] != '%') return false;
    auto amp = msg.find('&');
    if (amp == std::string::npos) return false;
    std::string sSize = msg.substr(1, amp - 1);
    std::string sFile = msg.substr(amp + 1);
    try { size = std::stoi(sSize); } catch (...) { return false; }
    if (size < 0 || size > 50 * 1024 * 1024) return false;
    filename = sFile.empty() ? "file.bin" : sFile;
    filename = basenameOnly(filename);
    for (char& ch : filename) {
        if (ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') ch = '_';
    }
    return true;
}

static void receiverThread() {
    std::string line;
    while (g_running && recvLine(g_sock, line)) {
        if (line.empty()) continue;

        // User list update: #user1;user2;...
        if (line[0] == '#') {
            auto list = split(line.substr(1), ';');
            {
                std::lock_guard<std::mutex> lk(g_mutex);
                g_users = list;
            }
            std::cout << "\n[Users] ";
            for (size_t i = 0; i < list.size(); ++i) {
                std::cout << list[i] << (i + 1 < list.size() ? ", " : "");
            }
            std::cout << "\n> " << std::flush;
            continue;
        }

        // Message from server: <Sender>~<Msg>
        auto posTilde = line.find('~');
        if (posTilde == std::string::npos) continue;
        std::string sender = line.substr(0, posTilde);
        std::string msg = line.substr(posTilde + 1);

        if (!msg.empty() && msg[0] == '%') {
            int size = 0;
            std::string filename;
            if (!parseFileHeader(msg, size, filename)) continue;

            std::vector<char> data;
            if (!recvExact(g_sock, data, size)) break;

            std::string outName = "received_" + filename;
            {
                std::ofstream f(outName, std::ios::binary);
                f.write(data.data(), data.size());
            }
            std::cout << "\n[File] from " << sender << ": " << outName << " (" << size << " bytes)\n> " << std::flush;
        } else {
            std::cout << "\n[" << sender << "] " << msg << "\n> " << std::flush;
        }
    }

    std::cout << "\n[Disconnected]\n";
    g_running = false;
}

static void printHelp() {
    std::cout <<
        "Commands:\n"
        "  /all <text>               send to all\n"
        "  /to <nickname> <text>     send privately\n"
        "  /fileall <path>           send file to all\n"
        "  /file <nickname> <path>   send file privately\n"
        "  /users                    show last received user list\n"
        "  /help                     show this help\n"
        "  /quit                     exit\n";
}

static bool sendText(const std::string& recipient, const std::string& text) {
    std::string line = recipient + "#" + g_nickname + "~" + text;
    return sendLine(g_sock, line);
}

static bool sendFile(const std::string& recipient, const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::cout << "Cannot open file: " << path << "\n";
        return false;
    }
    f.seekg(0, std::ios::end);
    std::streamoff sz = f.tellg();
    f.seekg(0, std::ios::beg);
    if (sz < 0 || sz > 50 * 1024 * 1024) {
        std::cout << "File too large (max 50MB).\n";
        return false;
    }

    std::vector<char> data((size_t)sz);
    if (sz > 0) f.read(data.data(), sz);

    std::string filename = basenameOnly(path);
    std::string headerMsg = "%" + std::to_string((int)sz) + "&" + filename;
    std::string line = recipient + "#" + g_nickname + "~" + headerMsg;

    if (!sendLine(g_sock, line)) return false;
    if ((int)sz > 0) return sendAll(g_sock, data.data(), (int)data.size());
    return true;
}

int main() {
    std::cout << "ChatClient (TCP, WinSock2)\n";

    std::string host, portStr, nickname;
    std::cout << "Server IP (default 127.0.0.1): ";
    std::getline(std::cin, host);
    if (host.empty()) host = "127.0.0.1";

    std::cout << "Port (default 5000): ";
    std::getline(std::cin, portStr);
    int port = 5000;
    if (!portStr.empty()) {
        try { port = std::stoi(portStr); } catch (...) { port = 5000; }
    }

    std::cout << "Nickname: ";
    std::getline(std::cin, nickname);
    if (nickname.empty()) nickname = "User";
    g_nickname = nickname;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }

    g_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_sock == INVALID_SOCKET) {
        std::cerr << "socket() failed\n";
        WSACleanup();
        return 1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
    addr.sin_port = htons((u_short)port);

    if (connect(g_sock, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        std::cerr << "connect() failed\n";
        closesocket(g_sock);
        WSACleanup();
        return 1;
    }

    // Register
    sendLine(g_sock, "#" + g_nickname);

    std::thread rx(receiverThread);

    std::cout << "Connected. Type /help for commands.\n> " << std::flush;

    std::string input;
    while (g_running && std::getline(std::cin, input)) {
        if (input.empty()) { std::cout << "> " << std::flush; continue; }

        if (input.rfind("/help", 0) == 0) {
            printHelp();
        } else if (input.rfind("/quit", 0) == 0) {
            g_running = false;
            break;
        } else if (input.rfind("/users", 0) == 0) {
            std::lock_guard<std::mutex> lk(g_mutex);
            std::cout << "Users: ";
            for (size_t i = 0; i < g_users.size(); ++i) {
                std::cout << g_users[i] << (i + 1 < g_users.size() ? ", " : "");
            }
            std::cout << "\n";
        } else if (input.rfind("/all ", 0) == 0) {
            sendText("All", input.substr(5));
        } else if (input.rfind("/to ", 0) == 0) {
            // /to nick text...
            std::istringstream iss(input.substr(4));
            std::string to;
            iss >> to;
            std::string text;
            std::getline(iss, text);
            if (!text.empty() && text[0] == ' ') text.erase(0, 1);
            if (to.empty() || text.empty()) {
                std::cout << "Usage: /to <nickname> <text>\n";
            } else {
                sendText(to, text);
            }
        } else if (input.rfind("/fileall ", 0) == 0) {
            sendFile("All", input.substr(9));
        } else if (input.rfind("/file ", 0) == 0) {
            // /file nick path
            std::istringstream iss(input.substr(6));
            std::string to, path;
            iss >> to;
            std::getline(iss, path);
            if (!path.empty() && path[0] == ' ') path.erase(0, 1);
            if (to.empty() || path.empty()) {
                std::cout << "Usage: /file <nickname> <path>\n";
            } else {
                sendFile(to, path);
            }
        } else {
            // default = broadcast text
            sendText("All", input);
        }

        std::cout << "> " << std::flush;
    }

    // shutdown
    g_running = false;
    shutdown(g_sock, SD_BOTH);
    closesocket(g_sock);
    WSACleanup();

    if (rx.joinable()) rx.join();
    return 0;
}
