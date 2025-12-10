#define NOMINMAX  // avoid Windows macros clobbering std::min/std::max
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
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

namespace {

constexpr const char* kDefaultHost = "127.0.0.1";
constexpr uint16_t kDefaultPort = 5555;
constexpr size_t kRecvBuffer = 4096;

std::atomic_bool g_running{true};
std::mutex g_clients_mutex;

struct Client {
    SOCKET socket;
    std::string peer;
};

std::vector<Client> g_clients;
fs::path g_log_path;
fs::path g_files_dir;
std::mutex g_log_mutex;

std::string TimestampNow() {
    using clock = std::chrono::system_clock;
    const auto now = clock::now();
    const auto t = clock::to_time_t(now);
    std::tm tm_buf{};
    localtime_s(&tm_buf, &t);

    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_buf);
    return buf;
}

void LogLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::ofstream out(g_log_path, std::ios::app);
    if (!out) {
        std::cerr << "[log] failed to open log file\n";
        return;
    }
    out << line << '\n';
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

void Broadcast(const std::string& message, SOCKET except_socket = INVALID_SOCKET) {
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    for (auto it = g_clients.begin(); it != g_clients.end();) {
        if (it->socket == except_socket) {
            ++it;
            continue;
        }
        if (!SendAll(it->socket, message.c_str(), message.size())) {
            closesocket(it->socket);
            it = g_clients.erase(it);
        } else {
            ++it;
        }
    }
}

std::vector<std::string> SplitFields(const std::string& line, char delim = '|') {
    std::vector<std::string> parts;
    std::stringstream ss(line);
    std::string item;
    while (std::getline(ss, item, delim)) parts.push_back(item);
    return parts;
}

bool SaveFilePayload(SOCKET sock,
                     std::string& buffer,
                     size_t bytes_expected,
                     const std::string& sender,
                     const std::string& filename) {
    const auto ts = TimestampNow();
    fs::path out_path = g_files_dir / (ts + "_" + filename);
    std::ofstream out(out_path, std::ios::binary);
    if (!out) {
        std::cerr << "[file] cannot open file for write: " << out_path << "\n";
        return false;
    }

    auto write_chunk = [&](const char* data, size_t len) {
        out.write(data, static_cast<std::streamsize>(len));
        return out.good();
    };

    // Consume already buffered data first.
    if (!buffer.empty() && bytes_expected > 0) {
        size_t take = std::min(bytes_expected, buffer.size());
        if (!write_chunk(buffer.data(), take)) return false;
        buffer.erase(0, take);
        bytes_expected -= take;
    }

    char chunk[kRecvBuffer];
    while (bytes_expected > 0) {
        int rc = recv(sock, chunk, sizeof(chunk), 0);
        if (rc <= 0) return false;
        size_t got = static_cast<size_t>(rc);
        if (got > bytes_expected) {
            // Write only the needed bytes, keep the rest in buffer.
            if (!write_chunk(chunk, bytes_expected)) return false;
            buffer.append(chunk + bytes_expected, got - bytes_expected);
            bytes_expected = 0;
        } else {
            if (!write_chunk(chunk, got)) return false;
            bytes_expected -= got;
        }
    }

    std::ostringstream sys_msg;
    sys_msg << "MSG|SYSTEM|User " << sender << " shared file '" << filename
            << "' saved at " << out_path.string() << " (" << out.tellp()
            << " bytes)\n";
    Broadcast(sys_msg.str());

    LogLine(ts + " FILE " + sender + " " + filename + " saved_to=" + out_path.string());
    return true;
}

void HandleClient(SOCKET client_socket, const std::string& peer) {
    {
        std::lock_guard<std::mutex> lock(g_clients_mutex);
        g_clients.push_back(Client{client_socket, peer});
    }
    LogLine(TimestampNow() + " CONNECT " + peer);

    std::string buffer;
    buffer.reserve(4096);

    const std::string hello = "MSG|SYSTEM|Welcome to local chat. Type messages or /sendfile <path>\n";
    SendAll(client_socket, hello.c_str(), hello.size());

    while (g_running.load()) {
        char chunk[kRecvBuffer];
        int rc = recv(client_socket, chunk, sizeof(chunk), 0);
        if (rc <= 0) break;
        buffer.append(chunk, chunk + rc);

        size_t pos = 0;
        while ((pos = buffer.find('\n')) != std::string::npos) {
            std::string line = buffer.substr(0, pos);
            buffer.erase(0, pos + 1);

            if (line.empty()) continue;
            auto parts = SplitFields(line);
            if (parts.size() >= 3 && parts[0] == "MSG") {
                const std::string& sender = parts[1];
                const std::string text = line.substr(5 + sender.size());  // skip MSG|<sender>|
                std::string broadcast_line = "MSG|" + sender + "|" + text + "\n";
                Broadcast(broadcast_line);  // шлем и отправителю, чтобы он видел свое сообщение
                LogLine(TimestampNow() + " MSG " + sender + " " + text);
            } else if (parts.size() == 3 && parts[0] == "NAME") {
                const std::string& old_name = parts[1];
                const std::string& new_name = parts[2];
                std::ostringstream sys;
                sys << "MSG|SYSTEM|User '" << old_name << "' is now '" << new_name << "'\n";
                Broadcast(sys.str());
                LogLine(TimestampNow() + " NAME_CHANGE " + old_name + " -> " + new_name);
            } else if (parts.size() == 4 && parts[0] == "FILE") {
                const std::string& sender = parts[1];
                const std::string& filename = parts[2];
                size_t bytes_expected = 0;
                try {
                    bytes_expected = std::stoull(parts[3]);
                } catch (...) {
                    std::cerr << "[file] bad size from " << peer << ": " << parts[3] << "\n";
                    continue;
                }
                if (!SaveFilePayload(client_socket, buffer, bytes_expected, sender, filename)) {
                    std::cerr << "[file] failed to save file from " << sender << "\n";
                    g_running = false;
                    break;
                }
            } else {
                std::cerr << "[warn] unknown line from " << peer << ": " << line << "\n";
            }
        }
    }

    closesocket(client_socket);
    {
        std::lock_guard<std::mutex> lock(g_clients_mutex);
        g_clients.erase(
            std::remove_if(g_clients.begin(), g_clients.end(),
                           [&](const Client& c) { return c.socket == client_socket; }),
            g_clients.end());
    }
    LogLine(TimestampNow() + " DISCONNECT " + peer);
}

BOOL WINAPI ConsoleHandler(DWORD signal) {
    if (signal == CTRL_C_EVENT) {
        g_running = false;
        return TRUE;
    }
    return FALSE;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (!SetConsoleCtrlHandler(ConsoleHandler, TRUE)) {
        std::cerr << "Failed to set console handler\n";
    }

    std::string host = (argc >= 2) ? argv[1] : kDefaultHost;
    uint16_t port = (argc >= 3) ? static_cast<uint16_t>(std::stoi(argv[2])) : kDefaultPort;

    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }

    SOCKET listen_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_socket == INVALID_SOCKET) {
        std::cerr << "socket() failed\n";
        WSACleanup();
        return 1;
    }

    sockaddr_in service{};
    service.sin_family = AF_INET;
    inet_pton(AF_INET, host.c_str(), &service.sin_addr);
    service.sin_port = htons(port);

    // Allow quick restart if a previous process left the port in TIME_WAIT.
    int opt = 1;
    setsockopt(listen_socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    if (bind(listen_socket, reinterpret_cast<sockaddr*>(&service), sizeof(service)) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err == WSAEADDRINUSE) {
            std::cerr << "bind() failed: address already in use (WSAEADDRINUSE). "
                         "Вероятно, другой экземпляр сервера уже слушает этот порт, "
                         "или сокет не освободился. Попробуйте: "
                         "1) закрыть старый сервер, 2) подождать 30 секунд, "
                         "или 3) указать другой порт: server.exe 127.0.0.1 5560\n";
        } else {
            std::cerr << "bind() failed: " << err << "\n";
        }
        closesocket(listen_socket);
        WSACleanup();
        return 1;
    }

    if (listen(listen_socket, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "listen() failed\n";
        closesocket(listen_socket);
        WSACleanup();
        return 1;
    }

    fs::path archive_dir = fs::current_path() / "archive";
    g_files_dir = archive_dir / "files";
    fs::create_directories(g_files_dir);
    g_log_path = archive_dir / "chat.log";

    std::cout << "Local chat server listening on " << host << ":" << port << "\n";
    std::cout << "Logs: " << g_log_path << "\n";

    std::vector<std::thread> workers;

    while (g_running.load()) {
        sockaddr_in client_info{};
        int client_info_len = sizeof(client_info);
        SOCKET client_socket = accept(listen_socket, reinterpret_cast<sockaddr*>(&client_info), &client_info_len);
        if (client_socket == INVALID_SOCKET) {
            if (g_running.load()) std::cerr << "accept() failed\n";
            break;
        }
        char addr_buf[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &client_info.sin_addr, addr_buf, sizeof(addr_buf));
        std::string peer = std::string(addr_buf) + ":" + std::to_string(ntohs(client_info.sin_port));
        std::cout << "[connect] " << peer << "\n";
        workers.emplace_back(HandleClient, client_socket, peer);
    }

    // shutdown
    closesocket(listen_socket);
    {
        std::lock_guard<std::mutex> lock(g_clients_mutex);
        for (const auto& c : g_clients) closesocket(c.socket);
    }
    for (auto& t : workers) if (t.joinable()) t.join();

    WSACleanup();
    std::cout << "Server stopped.\n";
    return 0;
}
