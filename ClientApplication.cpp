// ClientApplication.cpp : This file contains the 'main' function. Program execution begins and ends there.
//


#include <winsock2.h>
#include <ws2tcpip.h>
#include <filesystem>
#include <fstream>
#include <cstdint>
#include "ConsoleShell.cpp"
#include "RemoteSession.cpp"

#pragma comment(lib, "ws2_32.lib")


using namespace std;

//Verifies if a port number is valid
bool isValidPort(int port) {
    return port > 0 && port <= 65535;
}

//Verifies if an ip Address is valid
bool isValidIp(const std::string& ip) {
    sockaddr_in sa;
    return inet_pton(AF_INET, ip.c_str(), &(sa.sin_addr)) == 1;
}

/// Converts a character array into a std::string while excluding null characters.
string st_rem(char* word, size_t len) {
    string toAdd;
    for (int i = 0; i < len; i++) {
        if (word[i] != '\0') {
            toAdd.push_back(word[i]);
        }
    }
    return toAdd;
}

/// Initializes Winsock, creates a TCP socket, and repeatedly attempts to
/// establish a connection with the specified IP address and port.
static SOCKET createSocket(string ip, int port=123) {
    WSADATA wsadata;

    int word = WSAStartup(MAKEWORD(2, 2), &wsadata);
    if (word != 0) {
        cout << WSAGetLastError() << endl;
        WSACleanup();
        return 1;
    }

    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        cout << WSAGetLastError() << endl;
        WSACleanup();
        return 1;
    }
       
    sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    //addr.sin_addr.s_addr = inet_addr(ip.c_str());

    inet_pton(AF_INET, ip.c_str(), (sockaddr*)&addr.sin_addr);
    //cerr << "Connection Test: " << WSAGetLastError() << endl;

    //retry:
    //auto conn = connect(sock, (sockaddr*)&addr, sizeof(addr));
    while (connect(sock, (sockaddr*)&addr, sizeof(struct sockaddr_in)) == SOCKET_ERROR) {
        cerr << "Connection Error: " << WSAGetLastError() << endl;
        Sleep(500);
         //goto retry;

        //WSACleanup();
        //return -1;
    }
    cout << "Successfully Connect!!! \n";
    return sock;
}

struct FileHeader {
    uint64_t filesize;
    char filename[128];
    int size;
};

// std::string (UTF-8) to std::wstring
/// Converts a UTF-8 string into a wide-character string (UTF-16)
/// for compatibility with Windows Unicode APIs.
std::wstring toWide(const std::string& s)
{
    if (s.empty()) return {};

    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring result(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), result.data(), len);
    return result;
}

struct SzHdr {
    uint64_t size;
};

/// Provides an interactive local command execution interface using
/// ConsoleShell and displays the command exit code and captured output size.
std::string execute()
{
    ConsoleShell shell;
    std::wstring line;

    while (true) {
        std::cout << "\nCommand (empty line to exit): ";
        if (!std::getline(std::wcin, line) || line.empty())
            break;

        ConsoleShell::Result r = shell.execute(line);

        std::cout << "\n[exit code " << r.exitCode
            << (r.aborted ? ", stopped with F12" : "")
            << ", captured " << r.output.size() << " bytes]\n";
    }
    return 0;
}

/// Opens a local file in binary mode, sends its metadata to the connected
/// socket, and transfers the file contents in chunks.
void download(SOCKET sock, string filename) {
    ifstream file(filename, ios::binary | ios::ate);
    FileHeader hdr{};

    if (!file) {
        strncpy_s(hdr.filename, "error", sizeof(hdr.filename));
        hdr.size = 5;
        send(sock, reinterpret_cast<char*>(&hdr), sizeof(hdr), 0);
        return;
    }
    streamsize file_size = file.tellg();
    file.seekg(0);

    hdr.filesize = file_size;
    strncpy_s(hdr.filename, filename.c_str(), sizeof(hdr.filename));
    hdr.size = filename.size();

    send(sock, reinterpret_cast<char*>(&hdr), sizeof(hdr), 0);
      vector<char> fileBuffer (65536);
      
    while (file) {
        file.read(fileBuffer.data(), fileBuffer.size());
        auto byte_read = file.gcount();
        int oneMb = 0;
        if (byte_read > 0) {
            int byte_sent = 0;

            while (byte_sent < byte_read) {
                int n = send(sock, fileBuffer.data() + byte_sent, byte_read - byte_sent, 0);

                if(n == SOCKET_ERROR){
                    cerr << "Send Failed: " << WSAGetLastError() << endl;
                    return;
                }
                byte_sent += n;
				oneMb += n;
				char progress[4];
                if (oneMb >= 1048576) {
                  /*  int atotal = 0;
                    while (atotal < 4) {
					    int a = recv(sock, progress, 4, 0);
                        if (a <= 0) return;
                        atotal += a;
                    }*/
                    cout << "Sent " << oneMb << " bytes" << endl;
                    oneMb = 0;
				}   
            }
        }
    }

}

/// Creates a RemoteSession for the connected socket and executes
/// the supplied command. If no command is provided, it receives
/// one from the socket before starting the session.
void shell(SOCKET sock, string data="") {
    RemoteSession session(sock);   // your server-side class

    if (data == "") {
        vector<char> buffer(1024);
        int r = recv(sock, buffer.data(), buffer.size(), 0);
        if (r < 0) return;

        data = string(buffer.data(), r);
        if (data == "quit") {
            return;
        }
    }

    std::wstring cmmd = toWide(data);
    session.run(cmmd);
    //session.~RemoteSession();
    std::cout << "Done\n";
}

void processBtye(SOCKET sock) {
    //string dataToSend;
    auto old_path = std::filesystem::current_path();
    while (true) {
        //char* dataToSend = new char[sizeof(char) * 18384];
        //char *buffer= new char[sizeof(char)*1024];
        //char processed[1024];
        //cout << processed;
        //cout << "HELLO THERE" << endl;
        //cout << string(buffer, recved);
        char buffer[1024];
        vector<char> data;

        int recved = recv(sock, buffer, 1024, 0);
        string ext_buffer = string(buffer, recved);
        std::cout << "Command: " << ext_buffer << endl;

        if (ext_buffer == "q" || ext_buffer == "Q" || ext_buffer == "quit") {
            try {
                std::filesystem::current_path(old_path);
            }
            catch (const std::filesystem::filesystem_error& e) {
                //to_string(e.what());
                cout << e.what() << endl;
            }
            return; 
        }

        if (ext_buffer.substr(0, 9) == "download ") {
            auto current_path = std::filesystem::current_path().string();
            string file_path = current_path + '\\' + ext_buffer.substr(9, ext_buffer.length());
            cout << file_path << endl;
            //return;
            download(sock, file_path);
        }
        //if (ext_buffer.substr(0, 3) == "cd ") {
        //    try {
        //        std::filesystem::current_path(ext_buffer.substr(3, ext_buffer.length()));
        //        auto current_path = std::filesystem::current_path();
        //        //char szBuffer[sizeof(int)];
        //        FileHeader hdr{};
        //        strncpy_s(hdr.filename, buffer, ext_buffer.length());
        //        uint32_t size = static_cast<uint32_t>(current_path.string().length());
        //        uint32_t net_size = htonl(size);
        //        printf("Sending len=%u, hex=%08x, net_hex=%08x\n", size, size, htonl(size));
        //        //memcpy(buffer, &net_size, sizeof(int));
        //        //cout << szBuffer << endl;
        //        send(sock, reinterpret_cast<char*> (&net_size), 4, 0);
        //        send(sock, current_path.string().c_str(), current_path.string().size(), 0);
        //        //uint32_t size = static_cast<uint32_t>(0);
        //        net_size = htonl(0);
        //        send(sock, reinterpret_cast<char*> (&net_size), 4, 0);
        //    }
        //    catch(const std::filesystem::filesystem_error& e){
        //        string err = e.what();
        //        uint32_t size = static_cast<uint32_t>(err.length());
        //        size = htonl(size);
        //        send(sock, reinterpret_cast<char*> (&size), 4, 0);
        //        send(sock, err.c_str(), err.length(), 0);
        //        cout << err << endl;
        //        size = htonl(0);
        //        send(sock, reinterpret_cast<char*> (&size), 4, 0);
        //    }
        //}
        if (ext_buffer == "shell") {
            shell(sock);
        }
        else {
            shell(sock, ext_buffer);
        }
    //    else {
    //        FILE* fp;
    //        fp = _popen(string(buffer, recved).c_str(), "r");

    //        while (1) {
    //            int c = fread(buffer, 1, 1024, fp);
    //            int total = 0;
    //            //uint32_t size = static_cast<uint32_t>(c);
    //            //uint32_t net_size = htonl(size);

    //            if (c == 0) break;

    //            data.insert(data.end(), buffer, buffer + c);

    //        }
    //        cout << data.size() << endl;
    //        int total = 0;

    //        int c = data.size();
    //        uint32_t size = static_cast<uint32_t>(c);
    //        uint32_t net_size = htonl(size);
    //            //send(sock, reinterpret_cast<char*> (&net_size), 4, 0);
    ///*        while (total < data.size()) {
    //            int n = send(sock, buffer+total, c-total , 0);
    //            total += n;
    //            if (c == total) break;
    //            cout << "Total: " << total << endl;
    //            cout << "C: " << c << endl;
    //            cout << string(buffer, c) << endl;
    //        }*/

    //            //printf("Sending len=%u, hex=%08x, net_hex=%08x\n", size, size, htonl(size));
    //        //printf("Sending len=%u, hex=%08x, net_hex=%08x\n", net_size, net_size, htonl(net_size));
    //        //memcpy(buffer, &net_size, sizeof(int));
    //        //cout << szBuffer << endl;
    //        send(sock, reinterpret_cast<char*> (&net_size), 4, 0);

    //        //send(sock, to_string(data.size()).c_str(), to_string(data.size()).length(), 0);
    //        while (total < data.size()) {
    //            int sz = 0;
    //            ((data.size() - total) - 1024) <= 0 ? sz = 1024 : sz = data.size();
    //            total += send(sock, data.data(), sz, 0);
    //        }
    //        data.clear();
    //    }

        //cout <<"\n\n" << processed;
        //delete[] buffer;
        //delete[] processed;
        //dataToSend.clear();
        //cout << "Size Length : " << to_string(data.size()).length() << endl;
    }

}

/// Displays an interactive menu, sends the user's selected message
/// through the socket, and receives and displays the server's response.
void menu(SOCKET sock) {
    std::string msg = "";
    char recieved[1025];

    std::string choice = "";
rechoose:
    std::cout << "1. Send Message" << std::endl;
    //std::cout << "2. Recieve" << std::endl;
    std::cout << "3. Quit" << std::endl;
    std::cout << "Choose >> ";
    std::cin >> choice;
    std::cout << "" << std::endl;
    if (choice == "1") { 
        msg.clear();
        std::cin.clear();
        std::cout << "Enter Message: ";
        std::getline(std::cin, msg);
        send(sock, msg.c_str(), msg.length(), 0);
    }
    else if (choice == "3") return;
    else {
        std::cout << "Invalid Choice" << std::endl;
        goto rechoose;
    }
    int byte = recv(sock, recieved, sizeof(recieved), 0);
    std::cout << new std::string(recieved, byte) << std::endl;

}

// Single ASCII char
wchar_t wc = static_cast<wchar_t>('A');   // L'A'

//int main()
//{
//    //WSADATA wsa;
//    //WSAStartup(MAKEWORD(2, 2), &wsa);
//
//    //SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
//
//    //sockaddr_in addr{};
//    //addr.sin_family = AF_INET;
//    //addr.sin_port = htons(5000);
//    //addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   // localhost only for now
//
//    //bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
//    //listen(listener, SOMAXCONN);
//
//    //while (true)
//    //{
//        int port;
//    string ip;
//    st:
//    cout << "Enter ip Address: ";
//    getline(cin, ip);
//
//    if (!isValidIp(ip))goto st;
//
//    cout << "Enter Port number: ";
//    cin >> port;
//
//    //std::cout << ip << ":" << port << endl;
//
//    SOCKET sock = createSocket(ip, port);
//
//
//
//    //std::thread([sock]() {
//    while (true) {
//        RemoteSession session(sock);   // your server-side class
//        vector<char> buffer(1024);
//        int r = recv(sock, buffer.data(), buffer.size(), 0);
//        if (r < 0)break;
//        string data = string(buffer.begin(), buffer.end());
//        if (data == "quit") {
//            break;
//        }
//        std::wstring cmd = toWide(data);
//        session.run(cmd);
//        //session.~RemoteSession();
//        std::cout << "Done\n";
//    }
//    closesocket(sock);
//}




//int main()
//{
//    ConsoleShell shell;
//    std::wstring line;
//
//    while (true) {
//        std::cout << "\nCommand (empty line to exit): ";
//        if (!std::getline(std::wcin, line) || line.empty())
//            break;
//
//        ConsoleShell::Result r = shell.execute(line);
//
//        std::cout << "\n[exit code " << r.exitCode
//            << (r.aborted ? ", stopped with F12" : "")
//            << ", captured " << r.output.size() << " bytes]\n";
//    }
//    return 0;
//}


/// Entry point of the client application.
/// Collects the server IP address and port, establishes a TCP connection,
/// exchanges an initial message, processes incoming commands,
/// and releases networking resources before exiting.
int main()                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 
{
    int port;
    string ip;
    st:
    cout << "Enter ip Address: ";
    getline(cin, ip);

    if (!isValidIp(ip))goto st;

    cout << "Enter Port number: ";
    cin >> port;

    //std::cout << ip << ":" << port << endl;

    SOCKET sock = createSocket(ip, port);
    

    string sent="Hi from Client";
    char recieved[50];

    int byt = recv(sock, recieved, sizeof(recieved), 0);
    send(sock, sent.c_str(), sent.length(), 0);

    cout << string(recieved, byt) << endl;
    std::string choice = "";


    processBtye(sock);
    /*while (true) {
        menu(sock);
    }*/

    closesocket(sock);
    WSACleanup();

    //std::cout << "Hello World!\n";
    return 0;
}