// Linux/POSIX port of the supplied Windows socket/terminal client.
// Build: g++ -std=c++17 -Wall -Wextra -Wpedantic linux_remote_client.cpp -pthread -o remote_client
// g++ -std=c++17 -Wall -Wextra -Wpedantic server.cpp -pthread -o remote_client

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t MAX_FRAME_SIZE = 1024U * 1024U;
constexpr size_t FILE_BUFFER_SIZE = 64U * 1024U;

// Server-to-client application message types. These must match the server.
enum MessageType : uint8_t {
    OUTPUT_DATA = 1,
    COMMAND_DONE = 2,
    ERROR_DATA = 3
};

// The original program sends this structure directly over the wire.
// This is retained for compatibility with that existing Windows protocol.
// Both endpoints must use the same layout and little-endian representation.
struct FileHeader {
    uint64_t filesize;
    char filename[128];
    int32_t size;
};
static_assert(sizeof(FileHeader) == 144,
              "FileHeader layout differs from the original Windows x64 layout");

class TerminalMode {
public:
    TerminalMode() {
        if (!::isatty(STDIN_FILENO)) {
            throw std::runtime_error("Standard input is not a terminal");
        }

        if (::tcgetattr(STDIN_FILENO, &oldState_) == -1) {
            throw std::runtime_error(std::string("tcgetattr failed: ") +
                                     std::strerror(errno));
        }

        termios raw = oldState_;
        ::cfmakeraw(&raw);

        // cfmakeraw disables ISIG, so Ctrl+C is delivered as byte 0x03 and
        // can be forwarded to the remote pseudoterminal instead of killing
        // this local client.
        if (::tcsetattr(STDIN_FILENO, TCSANOW, &raw) == -1) {
            throw std::runtime_error(std::string("tcsetattr failed: ") +
                                     std::strerror(errno));
        }
        active_ = true;
    }

    ~TerminalMode() {
        restore();
    }

    TerminalMode(const TerminalMode&) = delete;
    TerminalMode& operator=(const TerminalMode&) = delete;

    void restore() noexcept {
        if (active_) {
            ::tcsetattr(STDIN_FILENO, TCSANOW, &oldState_);
            active_ = false;
        }
    }

private:
    termios oldState_{};
    bool active_ = false;
};

bool recvExact(int sock, void* destination, size_t length) {
    auto* data = static_cast<char*>(destination);

    while (length > 0) {
        const size_t chunk = std::min(length, static_cast<size_t>(1024U * 1024U));
        const ssize_t n = ::recv(sock, data, chunk, 0);

        if (n == 0) {
            return false; // Peer closed the connection.
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }

        data += n;
        length -= static_cast<size_t>(n);
    }

    return true;
}

bool sendAllSocket(int sock, const void* source, size_t length) {
    const auto* data = static_cast<const char*>(source);

    while (length > 0) {
        const size_t chunk = std::min(length, static_cast<size_t>(1024U * 1024U));
        // MSG_NOSIGNAL prevents Linux from terminating the process with
        // SIGPIPE when the peer has already closed the connection.
        const ssize_t n = ::send(sock, data, chunk, MSG_NOSIGNAL);

        if (n == 0) {
            return false;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }

        data += n;
        length -= static_cast<size_t>(n);
    }

    return true;
}

bool writeAllStdout(const char* data, size_t length) {
    while (length > 0) {
        const ssize_t n = ::write(STDOUT_FILENO, data, length);

        if (n == 0) {
            return false;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }

        data += n;
        length -= static_cast<size_t>(n);
    }

    return true;
}

bool isValidIp(const std::string& ip) {
    in_addr address{};
    return ::inet_pton(AF_INET, ip.c_str(), &address) == 1;
}

bool isValidPort(int port) {
    return port > 0 && port <= 65535;
}

int createListeningSocket(const std::string& ip, int port) {
    const int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock == -1) {
        std::cerr << "socket failed: " << std::strerror(errno) << '\n';
        return -1;
    }

    int reuse = 1;
    if (::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == -1) {
        std::cerr << "setsockopt(SO_REUSEADDR) failed: "
                  << std::strerror(errno) << '\n';
        ::close(sock);
        return -1;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));

    if (::inet_pton(AF_INET, ip.c_str(), &address.sin_addr) != 1) {
        std::cerr << "Invalid IPv4 address: " << ip << '\n';
        ::close(sock);
        return -1;
    }

    if (::bind(sock, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == -1) {
        std::cerr << "bind failed: " << std::strerror(errno) << '\n';
        ::close(sock);
        return -1;
    }

    return sock;
}

bool receiveFramedOutput(int sock, std::atomic<bool>& commandDone, std::atomic<bool>& connectionAlive) {
    while (true) {
        uint8_t type = 0;
        uint32_t networkLength = 0;

        if (!recvExact(sock, &type, sizeof(type)) ||
            !recvExact(sock, &networkLength, sizeof(networkLength))) {
            connectionAlive = false;
            commandDone = true;
            return false;
        }

        const uint32_t length = ntohl(networkLength);
        if (length > MAX_FRAME_SIZE) {
            std::cerr << "Protocol error: frame is too large ("
                      << length << " bytes).\n";
            connectionAlive = false;
            commandDone = true;
            return false;
        }

        std::vector<char> payload(length);
        if (length > 0 && !recvExact(sock, payload.data(), payload.size())) {
            connectionAlive = false;
            commandDone = true;
            return false;
        }

        switch (type) {
        case OUTPUT_DATA:
        case ERROR_DATA:
            if (!payload.empty() && !writeAllStdout(payload.data(), payload.size())) {
                std::cerr << "Could not write received data to the terminal.\n";
                connectionAlive = false;
                commandDone = true;
                return false;
            }
            break;

        case COMMAND_DONE:
            if (length != 0) {
                std::cerr << "Protocol error: COMMAND_DONE must have an empty payload.\n";
                connectionAlive = false;
            } else {
                static constexpr char doneMessage[] = "\r\n[Command completed]\r\n";
                writeAllStdout(doneMessage, sizeof(doneMessage) - 1);
            }
            commandDone = true;
            return true;

        default:
            std::cerr << "Protocol error: unknown message type "
                      << static_cast<unsigned int>(type) << ".\n";
            connectionAlive = false;
            commandDone = true;
            return false;
        }
    }
}

void shell(int sock, const std::string& initialCommand = {}) {
    std::atomic<bool> commandDone{false};
    std::atomic<bool> connectionAlive{true};

    // Start receiving before sending the command so fast server output cannot
    // arrive while the client is still setting up its receiver.
    std::thread receiver([&]() {
        receiveFramedOutput(sock, commandDone, connectionAlive);
    });

    if (!initialCommand.empty()) {
        // One-shot command: the server's command reader expects CR as delimiter.
        std::string request = initialCommand;
        request.push_back('\r');

        if (!sendAllSocket(sock, request.data(), request.size())) {
            std::cerr << "Could not send command: " << std::strerror(errno) << '\n';
            connectionAlive = false;
            commandDone = true;
        }
    } else {
        // Preserve the original protocol's interactive-shell marker.
        // The server must explicitly recognize this marker and enter its
        // interactive PTY mode; it is not an ordinary shell command.
        static constexpr char shellMarker[] = "shell";
        if (!sendAllSocket(sock, shellMarker, sizeof(shellMarker) - 1)) {
            std::cerr << "Could not request interactive shell.\n";
            connectionAlive = false;
            commandDone = true;
        } else {
            try {
                TerminalMode terminal;
                pollfd inputPoll{};
                inputPoll.fd = STDIN_FILENO;
                inputPoll.events = POLLIN;

                char input[256];
                while (!commandDone && connectionAlive) {
                    const int ready = ::poll(&inputPoll, 1, 100);

                    if (ready < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        std::cerr << "poll failed: " << std::strerror(errno) << '\n';
                        break;
                    }

                    if (ready == 0) {
                        continue; // Check commandDone again.
                    }

                    if (inputPoll.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                        break;
                    }

                    if (inputPoll.revents & POLLIN) {
                        const ssize_t count = ::read(STDIN_FILENO, input, sizeof(input));
                        if (count == 0) {
                            // Local terminal reached EOF (usually Ctrl+D).
                            std::cout <<"INPUT: " << input;
                            static constexpr char eofByte = '\x04';
                            sendAllSocket(sock, &eofByte, 1);
                            break;
                        }
                        if (count < 0) {
                            if (errno == EINTR) {
                                continue;
                            }
                            std::cerr << "Terminal read failed: " << std::strerror(errno) << '\n';
                            break;
                        }

                        // In raw terminal mode, arrow keys and function keys
                        // already arrive as their ANSI escape byte sequences.
                        // Ctrl+C arrives as 0x03 and is forwarded to the remote PTY.
                        if (!sendAllSocket(sock, input, static_cast<size_t>(count))) {
                            connectionAlive = false;
                            commandDone = true;
                            break;
                        }
                    }
                }
            } catch (const std::exception& ex) {
                std::cerr << "Terminal setup failed: " << ex.what() << '\n';
                commandDone = true;
            }
        }
    }

    // For one-shot commands this waits for COMMAND_DONE. For interactive mode,
    // it waits until the remote PTY reports completion or the connection drops.
    while (!receiver.joinable()){
        _sleep(1000)
    }
    receiver.join();
}

bool receiveFile(int sock, const std::string& localFilename) {
    FileHeader header{};
    if (!recvExact(sock, &header, sizeof(header))) {
        std::cerr << "Could not receive complete file header.\n";
        return false;
    }

    const std::string remoteName(header.filename,
                                 strnlen(header.filename, sizeof(header.filename)));
    if (remoteName == "error") {
        std::cerr << "Server reported a file-transfer error.\n";
        return false;
    }

    const uint64_t totalSize = header.filesize;
    std::ofstream output(localFilename, std::ios::binary);
    if (!output) {
        std::cerr << "Could not open local file for writing: "
                  << localFilename << '\n';
        return false;
    }

    std::vector<char> buffer(FILE_BUFFER_SIZE);
    uint64_t remaining = totalSize;
    uint64_t received = 0;

    while (remaining > 0) {
        const size_t wanted = static_cast<size_t>(
            std::min<uint64_t>(remaining, buffer.size()));
        const ssize_t n = ::recv(sock, buffer.data(), wanted, 0);

        if (n == 0) {
            std::cerr << "Peer disconnected during file transfer.\n";
            return false;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::cerr << "File receive failed: " << std::strerror(errno) << '\n';
            return false;
        }

        output.write(buffer.data(), n);
        if (!output) {
            std::cerr << "Writing downloaded file failed.\n";
            return false;
        }

        received += static_cast<uint64_t>(n);
        remaining -= static_cast<uint64_t>(n);

        const unsigned int percent = totalSize == 0
            ? 100U
            : static_cast<unsigned int>((received * 100U) / totalSize);
        std::cout << "\rDownloading: " << percent << '%' << std::flush;
    }

    std::cout << "\rDownload complete: " << localFilename << "\n";
    return true;
}

void processBytes(int sock) {
    std::string command;

    while (true) {
        std::cout << "\nEnter Command ~$ " << std::flush;
        if (!std::getline(std::cin, command)) {
            break;
        }

        if (command == "q" || command == "Q") {
            // The command receiver on the other side reads through CR and
            // recognizes the word "quit" as the connection-level exit.
            static constexpr char quitCommand[] = "quit\r";
            if (!sendAllSocket(sock, quitCommand, sizeof(quitCommand) - 1)) {
                std::cerr << "Could not send quit command.\n";
            }
            return;
        }

        constexpr const char* downloadPrefix = "download ";
        if (command.rfind(downloadPrefix, 0) == 0) {
            const std::string filename = command.substr(std::strlen(downloadPrefix));
            if (filename.empty()) {
                std::cerr << "Usage: download <remote-path>\n";
                continue;
            }
            receiveFile(sock, filename);
        } else if (command == "shell") {
            shell(sock);
        } else if (!command.empty()) {
            shell(sock, command);
        }
    }
}

} // namespace

int main() {
    std::string ip;
    int port = 4000;

    while (true) {
        std::cout << "Enter bind IP (for local testing use 127.0.0.1): ";
        if (!std::getline(std::cin, ip)) {
            return 1;
        }
        if (isValidIp(ip)) {
            break;
        }
        std::cerr << "Invalid IPv4 address.\n";
    }

    while (true) {
        std::cout << "Enter Port: ";
        if (!(std::cin >> port)) {
            std::cin.clear();
            std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
            std::cerr << "Please enter a numeric port.\n";
            continue;
        }
        std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');

        if (isValidPort(port)) {
            break;
        }
        std::cerr << "Port must be between 1 and 65535.\n";
    }

    const int listeningSocket = createListeningSocket(ip, port);
    if (listeningSocket == -1) {
        return 1;
    }

    if (::listen(listeningSocket, 1) == -1) {
        std::cerr << "listen failed: " << std::strerror(errno) << '\n';
        ::close(listeningSocket);
        return 1;
    }

    std::cout << "Waiting for a connection on " << ip << ':' << port << " ...\n";

    sockaddr_in peerAddress{};
    socklen_t peerLength = sizeof(peerAddress);
    const int clientSocket = ::accept(
        listeningSocket,
        reinterpret_cast<sockaddr*>(&peerAddress),
        &peerLength);

    if (clientSocket == -1) {
        std::cerr << "accept failed: " << std::strerror(errno) << '\n';
        ::close(listeningSocket);
        return 1;
    }

    char peerIp[INET_ADDRSTRLEN]{};
    ::inet_ntop(AF_INET, &peerAddress.sin_addr, peerIp, sizeof(peerIp));
    std::cout << "Connected: " << peerIp << ':' << ntohs(peerAddress.sin_port) << '\n';

    // Preserve the original initial greeting exchange. The peer must use the
    // same unframed greeting protocol before the framed shell protocol begins.
    std::string greeting;
    std::cout << "Enter a message: ";
    if (!std::getline(std::cin, greeting)) {
        ::close(clientSocket);
        ::close(listeningSocket);
        return 1;
    }

    if (!sendAllSocket(clientSocket, greeting.data(), greeting.size())) {
        std::cerr << "Sending greeting failed.\n";
    } else {
        char response[50];
        const ssize_t n = ::recv(clientSocket, response, sizeof(response), 0);
        if (n > 0) {
            std::cout << "Peer: " << std::string(response, static_cast<size_t>(n)) << '\n';
        } else if (n == 0) {
            std::cerr << "Peer closed the connection during greeting.\n";
        } else if (errno != EINTR) {
            std::cerr << "Receiving greeting response failed: "
                      << std::strerror(errno) << '\n';
        }
    }

    processBytes(clientSocket);

    // The accepted socket and listening socket have distinct lifetimes.
    ::shutdown(clientSocket, SHUT_RDWR);
    ::close(clientSocket);
    ::close(listeningSocket);

    return 0;
}
