#include "RemoteSession.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iostream>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>

enum MessageType : uint8_t
{
    OUTPUT_DATA = 1,
    COMMAND_DONE = 2,
    ERROR_DATA = 3
};

class RemoteSession
{
public:
    explicit RemoteSession(SOCKET s) : sock_(s) {}
    ~RemoteSession() { teardown();}

    RemoteSession(const RemoteSession&) = delete;
    RemoteSession& operator=(const RemoteSession&) = delete;

    //void run(const std::wstring& command)
    //{
    //    if (!authenticate())
    //        return;

    //    if (!createConsole(COORD{ 120, 30 }) || !startShell(command))
    //        return;                           // destructor handles cleanup


    //    outputThread_ = std::thread(&RemoteSession::outputLoop, this);
    //    exitWatcher_ = std::thread([this]() {
    //        WaitForSingleObject(hProcess_, INFINITE);
    //        processExited_ = true;
    //    });

    //    inputLoop();

    //    if (connected_)
    //    {
    //        sendFrame(COMMAND_DONE, nullptr, 0);
    //    }
    //}
    //
    void run(const std::wstring& command)
    {
        if (!authenticate())
        {
            const char msg[] = "Authentication failed.\r\n";

            sendFrame(ERROR_DATA, msg, sizeof(msg) - 1);
            sendFrame(COMMAND_DONE, nullptr, 0);
            return;
        }

        if (!createConsole(COORD{ 120, 30 }) ||
            !startShell(command))
        {
            const char msg[] = "Failed to create console or start process.\r\n";

            teardown();

            if (connected_)
            {
                sendFrame(ERROR_DATA, msg, sizeof(msg) - 1);
                sendFrame(COMMAND_DONE, nullptr, 0);
            }

            return;
        }

        outputThread_ = std::thread(
            &RemoteSession::outputLoop, this
        );

        exitWatcher_ = std::thread([this]()
            {
                WaitForSingleObject(hProcess_, INFINITE);
                processExited_ = true;
            });

        inputLoop();

        // Wait for process termination and drain remaining output.
        teardown();

        // IMPORTANT: Send this only after outputThread_ has joined.
        if (connected_)
        {
            sendFrame(COMMAND_DONE, nullptr, 0);
        }
    }
private:
    // Phase 1: security check before any shell is created
    bool authenticate()
    {
        // Receive credentials or a key challenge, verify them, return false on failure.
        return true;   // placeholder: replace before real use
    }

    // Phase 2: pipes and pseudo console
    bool createConsole(COORD size)
    {
        HANDLE inRead = nullptr, outWrite = nullptr;

        if (!CreatePipe(&inRead, &hPipeIn_, nullptr, 0) ||
            !CreatePipe(&hPipeOut_, &outWrite, nullptr, 0))
            return false;

        HRESULT hr = CreatePseudoConsole(size, inRead, outWrite, 0, &hPC_);

        // ConPTY keeps its own copies, so the server closes its copies now.
        CloseHandle(inRead);
        CloseHandle(outWrite);

        return SUCCEEDED(hr);
    }

    bool startShell(const std::wstring& command)
    {
        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
        std::vector<BYTE> attrBuf(attrSize);

        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(STARTUPINFOEXW);
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());

        if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrSize) ||
            !UpdateProcThreadAttribute(si.lpAttributeList, 0,
                PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hPC_, sizeof(HPCON), nullptr, nullptr))
            return false;

        // /c runs the command and then exits, so the session ends when the command does.
        std::wstring cmdLine = L"cmd.exe /c " + command;
        std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
        cmdBuf.push_back(L'\0');

        PROCESS_INFORMATION pi{};
        BOOL created = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
            EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &si.StartupInfo, &pi);

        DeleteProcThreadAttributeList(si.lpAttributeList);

        if (!created)
            return false;

        CloseHandle(pi.hThread);
        hProcess_ = pi.hProcess;
        return true;
    }

    // Phase 3a: ConPTY output -> socket (runs on its own thread)
    
    //void outputLoop()
    //{
    //    char chunk[4096];
    //    DWORD bytesRead = 0;
    //    while (ReadFile(hPipeOut_, chunk, sizeof(chunk), &bytesRead, nullptr) && bytesRead > 0)
    //    {
    //        std::cout << "Byte read: " << bytesRead << '\n';
    //        // If the client is gone, keep reading and discarding. Stopping early
    //        // can leave ClosePseudoConsole waiting on output that never gets drained.
    //        if (connected_)
    //            connected_ = sendAll(chunk, bytesRead);
    //    }
    //}

    void outputLoop()
    {
        char chunk[4096];
        DWORD bytesRead = 0;

        while (ReadFile(
            hPipeOut_,
            chunk,
            sizeof(chunk),
            &bytesRead,
            nullptr) && bytesRead > 0)
        {
            std::cout << "Byte read: " << bytesRead << '\n';

            if (connected_)
            {
                if (!sendFrame(
                    OUTPUT_DATA,
                    chunk,
                    bytesRead))
                {
                    connected_ = false;
                }
            }

            // Continue draining the pipe even if the client disconnects.
        }
    }

    // Phase 3b: socket -> ConPTY input (runs on the calling thread)

    void inputLoop()
    {
        std::vector<char> buf(1024);

        while (!processExited_ && connected_)
        {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(sock_, &readSet);

            timeval timeout{};
            timeout.tv_sec = 0;
            timeout.tv_usec = 100000; // 100 ms

            int ready = select(
                0, &readSet, nullptr, nullptr, &timeout
            );

            if (ready == 0)
                continue;

            if (ready == SOCKET_ERROR)
            {
                connected_ = false;
                break;
            }

            int n = recv(sock_, buf.data(), static_cast<int>(buf.size()), 0);

            if (n <= 0)
            {
                connected_ = false;
                break;
            }

            DWORD written = 0;

            if (!WriteFile( hPipeIn_, buf.data(), static_cast<DWORD>(n), &written, nullptr))
            {
                // The process may have closed its input.
                break;
            }

            std::cout << "Byte written: " << written << '\n';
        }
    }
    
  
    bool sendAll(const char* data, size_t len)
    {
        std::lock_guard<std::mutex> lock(sendMutex_);
        while (len > 0)
        {
            int n = send(sock_, data, static_cast<int>(len), 0);
            if (n <= 0)
                return false;
            data += n;
            len -= n;
        }
        return true;
    }

    bool sendAllUnlocked(const char* data, size_t len)
    {
        while (len > 0)
        {
            int chunk = static_cast<int>(
                (std::min)(len, static_cast<size_t>(INT_MAX))
                );

            int n = send(sock_, data, chunk, 0);

            if (n <= 0)
                return false;

            data += n;
            len -= n;
        }

        return true;
    }

    bool sendFrame(uint8_t type, const char* payload, uint32_t length)
    {
        std::lock_guard<std::mutex> lock(sendMutex_);

        // Construct the five-byte message header.
        char header[5];

        header[0] = static_cast<char>(type);

        uint32_t networkLength = htonl(length);

        std::memcpy(header + 1, &networkLength, sizeof(networkLength));

        // Send header first, followed by payload.
        if (!sendAllUnlocked(header, sizeof(header)))
            return false;

        if (length > 0)
        {
            if (!sendAllUnlocked(payload, length))
                return false;
        }

        return true;
    }

    // Phase 4: shut everything down in the correct order
    void teardown()
    {
        // 1. Stop the child process if it is still running.
        if (hProcess_)
        {
            DWORD state = WaitForSingleObject(hProcess_, 0);

            if (state == WAIT_TIMEOUT)
            {
                TerminateProcess(hProcess_, 1);
            }

            WaitForSingleObject(hProcess_, INFINITE);
        }

        // 2. Wait for the watcher.
        if (exitWatcher_.joinable())
            exitWatcher_.join();

        // 3. Now close the process handle.
        if (hProcess_)
        {
            CloseHandle(hProcess_);
            hProcess_ = nullptr;
        }

        // 4. Close ConPTY while outputLoop is still reading.
        if (hPC_)
        {
            ClosePseudoConsole(hPC_);
            hPC_ = nullptr;
        }

        // 5. Drain and finish output.
        if (outputThread_.joinable())
            outputThread_.join();

        // 6. Close remaining pipe handles.
        if (hPipeIn_)
        {
            CloseHandle(hPipeIn_);
            hPipeIn_ = nullptr;
        }

        if (hPipeOut_)
        {
            CloseHandle(hPipeOut_);
            hPipeOut_ = nullptr;
        }
    }

    SOCKET sock_;
    std::atomic<bool> connected_{ true };
    std::mutex sendMutex_;
    std::atomic<bool> processExited_{ false };

    HANDLE hPipeIn_ = nullptr;      // keystrokes -> shell
    HANDLE hPipeOut_ = nullptr;     // shell output -> server
    HPCON  hPC_ = nullptr;
    HANDLE hProcess_ = nullptr;
    std::thread outputThread_;
    std::thread exitWatcher_;
};
