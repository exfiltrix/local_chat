#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace fs = std::filesystem;

constexpr const char* kDefaultHost = "127.0.0.1";
constexpr uint16_t kDefaultPort = 5555;
constexpr size_t kSendChunk = 4096;

std::atomic_bool g_running{true};
std::mutex g_out_mutex;

std::string NowHHMM() {
    using clock = std::chrono::system_clock;
    const auto now = clock::now();
    const auto t = clock::to_time_t(now);
    std::tm tm_buf{};
    localtime_s(&tm_buf, &t);
    char buf[6];
    strftime(buf, sizeof(buf), "%H:%M", &tm_buf);
    return buf;
}

void PrintLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_out_mutex);
    std::cout << line << "\n> " << std::flush;
}

bool SendAll(SOCKET sock, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int rc = send(sock, data + sent, static_cast<int>(len - sent), 0);
        if (rc <= 0) return false;
        sent += static_cast<size_t>(rc);
    }
    return true;
}

void Receiver(SOCKET sock) {
    std::string buffer;
    buffer.reserve(4096);
    char chunk[4096];
    while (g_running.load()) {
        int rc = recv(sock, chunk, sizeof(chunk), 0);
        if (rc <= 0) break;
        buffer.append(chunk, chunk + rc);
        size_t pos = 0;
        while ((pos = buffer.find('\n')) != std::string::npos) {
            std::string line = buffer.substr(0, pos);
            buffer.erase(0, pos + 1);
            if (line.rfind("MSG|", 0) == 0) {
                auto second_bar = line.find('|', 4);
                if (second_bar != std::string::npos) {
                    std::string sender = line.substr(4, second_bar - 4);
                    std::string text = line.substr(second_bar + 1);
                    std::ostringstream out;
                    out << "[" << NowHHMM() << "] " << sender << ": " << text;
                    PrintLine(out.str());
                } else {
                    PrintLine(line);
                }
            } else {
                PrintLine(line);
            }
        }
    }
    g_running = false;
}

bool SendFile(SOCKET sock, const std::string& username, const fs::path& path) {
    if (!fs::exists(path) || !fs::is_regular_file(path)) {
        std::cerr << "File not found: " << path << "\n";
        return false;
    }
    const auto filename = path.filename().string();
    const auto size = fs::file_size(path);
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::cerr << "Cannot open file: " << path << "\n";
        return false;
    }

    std::ostringstream header;
    header << "FILE|" << username << "|" << filename << "|" << size << "\n";
    const auto header_str = header.str();
    if (!SendAll(sock, header_str.c_str(), header_str.size())) {
        std::cerr << "Failed to send header\n";
        return false;
    }

    std::vector<char> buf(kSendChunk);
    size_t sent = 0;
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        std::streamsize got = in.gcount();
        if (got > 0) {
            if (!SendAll(sock, buf.data(), static_cast<size_t>(got))) {
                std::cerr << "Failed while sending file data\n";
                return false;
            }
            sent += static_cast<size_t>(got);
        }
    }
    std::cout << "[you] sent file '" << filename << "' (" << sent << " bytes)\n";
    return true;
}

int main(int argc, char* argv[]) {
    std::string username = (argc >= 2) ? argv[1] : "user";
    std::string host = (argc >= 3) ? argv[2] : kDefaultHost;
    uint16_t port = (argc >= 4) ? static_cast<uint16_t>(std::stoi(argv[3])) : kDefaultPort;

    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }

    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        std::cerr << "socket() failed\n";
        WSACleanup();
        return 1;
    }

    sockaddr_in server{};
    server.sin_family = AF_INET;
    inet_pton(AF_INET, host.c_str(), &server.sin_addr);
    server.sin_port = htons(port);

    if (connect(sock, reinterpret_cast<sockaddr*>(&server), sizeof(server)) == SOCKET_ERROR) {
        std::cerr << "connect() failed: " << WSAGetLastError() << "\n";
        closesocket(sock);
        WSACleanup();
        return 1;
    }

    std::cout << "Connected as '" << username << "' to " << host << ":" << port << "\n";
    std::cout << "Commands: type message and Enter. /sendfile <path>, /quit\n";
    std::cout << "> " << std::flush;

    std::thread recv_thread(Receiver, sock);

    std::string line;
    while (g_running.load() && std::getline(std::cin, line)) {
        if (line == "/quit") {
            break;
        }
        if (line.rfind("/nick", 0) == 0) {
            std::istringstream ss(line);
            std::string cmd, new_name;
            ss >> cmd >> new_name;
            if (new_name.empty()) {
                PrintLine("Usage: /nick <new_name>");
                continue;
            }
            std::string payload = "NAME|" + username + "|" + new_name + "\n";
            if (!SendAll(sock, payload.c_str(), payload.size())) {
                std::cerr << "Send failed\n";
                break;
            }
            username = new_name;
            PrintLine("You are now '" + username + "'");
            continue;
        }
        if (line.rfind("/sendfile", 0) == 0) {
            std::istringstream ss(line);
            std::string cmd, path_str;
            ss >> cmd >> path_str;
            if (path_str.empty()) {
                std::cout << "Usage: /sendfile <path>\n";
                continue;
            }
            SendFile(sock, username, fs::u8path(path_str));
            continue;
        }
        if (line.empty()) continue;
        std::string payload = "MSG|" + username + "|" + line + "\n";
        if (!SendAll(sock, payload.c_str(), payload.size())) {
            std::cerr << "Send failed\n";
            break;
        }
    }

    g_running = false;
    shutdown(sock, SD_BOTH);
    closesocket(sock);
    if (recv_thread.joinable()) recv_thread.join();
    WSACleanup();
    std::cout << "Disconnected.\n";
    return 0;
}
