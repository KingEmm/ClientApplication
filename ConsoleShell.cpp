#include <windows.h>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <stdexcept>

class ConsoleShell
{
public:
    struct Result
    {
        DWORD       exitCode = 0;
        bool        aborted = false;   // true if F12 was pressed
        std::string output;             // raw UTF-8 bytes, including VT sequences
    };

    ConsoleShell()
        : hIn_(GetStdHandle(STD_INPUT_HANDLE)),
        hOut_(GetStdHandle(STD_OUTPUT_HANDLE))
    {
    }

    ~ConsoleShell()
    {
        closeSession();
    }

    Result execute(const std::wstring& command)


    {
        Result result;

        {
            std::lock_guard<std::mutex> lock(outputMutex_);
            output_.clear();
        }

        ConsoleState state(hIn_, hOut_);

        // Pipes: the pseudo console reads our input from inRead and writes its output to outWrite.
        HANDLE inRead = nullptr;
        HANDLE outWrite = nullptr;

        if (!CreatePipe(&inRead, &hPipeIn_, nullptr, 0) ||
            !CreatePipe(&hPipeOut_, &outWrite, nullptr, 0))
        {
            closeSession();
            throw std::runtime_error("CreatePipe failed");
        }

        // Pseudo console matches the current window size.
        CONSOLE_SCREEN_BUFFER_INFO csbi{};
        GetConsoleScreenBufferInfo(hOut_, &csbi);
        COORD size{
            static_cast<SHORT>(csbi.srWindow.Right - csbi.srWindow.Left + 1),
            static_cast<SHORT>(csbi.srWindow.Bottom - csbi.srWindow.Top + 1)
        };

        HRESULT hr = CreatePseudoConsole(size, inRead, outWrite, 0, &hPC_);

        // ConPTY keeps its own copies of these handles, so we close ours.
        CloseHandle(inRead);
        CloseHandle(outWrite);

        if (FAILED(hr))
        {
            closeSession();
            throw std::runtime_error("CreatePseudoConsole failed");
        }

        // Attach the pseudo console to the child process.
        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
        std::vector<BYTE> attrBuf(attrSize);

        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(STARTUPINFOEXW);
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());

        if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrSize) ||
            !UpdateProcThreadAttribute(si.lpAttributeList, 0,
                PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                hPC_, sizeof(HPCON), nullptr, nullptr))
        {
            closeSession();
            throw std::runtime_error("Failed to set up process attributes");
        }

        // CreateProcessW needs a writable command line buffer.
        std::wstring cmdLine = L"cmd.exe /c " + command;
        std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
        cmdBuf.push_back(L'\0');

        PROCESS_INFORMATION pi{};
        BOOL created = CreateProcessW(
            nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
            EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
            &si.StartupInfo, &pi);

        DeleteProcThreadAttributeList(si.lpAttributeList);

        if (!created)
        {
            closeSession();
            throw std::runtime_error("CreateProcessW failed");
        }

        CloseHandle(pi.hThread);

        outputThread_ = std::thread(&ConsoleShell::outputLoop, this);

        result.aborted = waitForCompletion(pi.hProcess);
        GetExitCodeProcess(pi.hProcess, &result.exitCode);

        closeSession();          // closes the pseudo console and joins the output thread
        CloseHandle(pi.hProcess);

        {
            std::lock_guard<std::mutex> lock(outputMutex_);
            result.output = output_;
        }

        return result;
    }

private:
    // Saves console modes on construction and restores them on destruction.
    class ConsoleState
    {
    public:
        ConsoleState(HANDLE hIn, HANDLE hOut)
            : hIn_(hIn), hOut_(hOut)
        {
            GetConsoleMode(hIn_, &oldInMode_);
            GetConsoleMode(hOut_, &oldOutMode_);
            oldCodePage_ = GetConsoleOutputCP();

            DWORD rawIn = oldInMode_ & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
            SetConsoleMode(hIn_, rawIn);
            SetConsoleMode(hOut_, oldOutMode_ | ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT);
            SetConsoleOutputCP(CP_UTF8);
        }

        ~ConsoleState()
        {
            SetConsoleMode(hIn_, oldInMode_);
            SetConsoleMode(hOut_, oldOutMode_);
            SetConsoleOutputCP(oldCodePage_);
        }

        ConsoleState(const ConsoleState&) = delete;
        ConsoleState& operator=(const ConsoleState&) = delete;

    private:
        HANDLE hIn_;
        HANDLE hOut_;
        DWORD  oldInMode_ = 0;
        DWORD  oldOutMode_ = 0;
        UINT   oldCodePage_ = 0;
    };

    // Reads the child's output and saves it while echoing it to the screen.
    void outputLoop()
    {
        char  chunk[4096];
        DWORD bytesRead = 0;

        while (ReadFile(hPipeOut_, chunk, sizeof(chunk), &bytesRead, nullptr) && bytesRead > 0)
        {
            {
                std::lock_guard<std::mutex> lock(outputMutex_);
                output_.append(chunk, bytesRead);
            }

            DWORD written = 0;
            WriteFile(hOut_, chunk, bytesRead, &written, nullptr);
        }
    }

    // Forwards keystrokes to the child until it exits or F12 is pressed.
    // Returns true if the user aborted.
    bool waitForCompletion(HANDLE hProcess)
    {
        while (true)
        {
            if (WaitForSingleObject(hProcess, 0) == WAIT_OBJECT_0)
                return false;

            DWORD pending = 0;
            GetNumberOfConsoleInputEvents(hIn_, &pending);
            if (pending == 0)
            {
                Sleep(10);
                continue;
            }

            INPUT_RECORD records[64];
            DWORD count = 0;
            if (!ReadConsoleInputW(hIn_, records, 64, &count))
                continue;

            for (DWORD i = 0; i < count; ++i)
            {
                if (records[i].EventType != KEY_EVENT)
                    continue;

                const KEY_EVENT_RECORD& key = records[i].Event.KeyEvent;
                if (!key.bKeyDown)
                    continue;

                if (key.wVirtualKeyCode == VK_F12)
                {
                    TerminateProcess(hProcess, 1);
                    WaitForSingleObject(hProcess, INFINITE);
                    return true;
                }

                std::string bytes = keyToBytes(key);
                if (!bytes.empty())
                {
                    DWORD written = 0;
                    WriteFile(hPipeIn_, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
                }
            }
        }
    }

    // Converts a key press into the bytes a terminal program expects.
    static std::string keyToBytes(const KEY_EVENT_RECORD& key)
    {
        switch (key.wVirtualKeyCode)
        {
        case VK_UP:     return "\x1b[A";
        case VK_DOWN:   return "\x1b[B";
        case VK_RIGHT:  return "\x1b[C";
        case VK_LEFT:   return "\x1b[D";
        case VK_HOME:   return "\x1b[H";
        case VK_END:    return "\x1b[F";
        case VK_DELETE: return "\x1b[3~";
        }

        wchar_t ch = key.uChar.UnicodeChar;
        if (ch == 0)
            return {};

        char buf[8];
        int n = WideCharToMultiByte(CP_UTF8, 0, &ch, 1, buf, sizeof(buf), nullptr, nullptr);
        return std::string(buf, n > 0 ? static_cast<size_t>(n) : 0);
    }

    // Releases the pseudo console, pipes and output thread. Safe to call more than once.
    void closeSession()
    {
        if (hPC_)
        {
            ClosePseudoConsole(hPC_);   // ends the output pipe so outputLoop exits
            hPC_ = nullptr;
        }

        if (outputThread_.joinable())
            outputThread_.join();

        if (hPipeIn_) { CloseHandle(hPipeIn_);  hPipeIn_ = nullptr; }
        if (hPipeOut_) { CloseHandle(hPipeOut_); hPipeOut_ = nullptr; }
    }

    HANDLE hIn_;
    HANDLE hOut_;
    HANDLE hPipeIn_ = nullptr;   // write end: keystrokes go to the child
    HANDLE hPipeOut_ = nullptr;   // read end: child output comes from here
    HPCON  hPC_ = nullptr;

    std::thread   outputThread_;
    std::mutex    outputMutex_;
    std::string   output_;
};
