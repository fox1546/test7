#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#include <iostream>
#include <vector>
#include <string>
#include <sstream>
#include <map>
#include <set>
#include <fstream>
#include <cstdint>
#include <process.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")

#define DEFAULT_PORT 8000
#define BUFFER_SIZE 4096
#define CANVAS_WIDTH 800
#define CANVAS_HEIGHT 600
#define DEFAULT_LINE_WIDTH 5

class WebSocketFrame {
public:
    enum Opcode {
        CONTINUATION = 0x0,
        TEXT = 0x1,
        BINARY = 0x2,
        CLOSE = 0x8,
        PING = 0x9,
        PONG = 0xA
    };

    Opcode opcode;
    bool fin;
    bool masked;
    uint64_t payloadLength;
    uint32_t maskingKey;
    std::vector<uint8_t> payload;

    WebSocketFrame() : opcode(TEXT), fin(true), masked(false), payloadLength(0), maskingKey(0) {}

    static WebSocketFrame createTextFrame(const std::string& text) {
        WebSocketFrame frame;
        frame.opcode = TEXT;
        frame.fin = true;
        frame.masked = false;
        frame.payloadLength = text.size();
        frame.payload.assign(text.begin(), text.end());
        return frame;
    }

    static WebSocketFrame createCloseFrame() {
        WebSocketFrame frame;
        frame.opcode = CLOSE;
        frame.fin = true;
        frame.masked = false;
        frame.payloadLength = 0;
        return frame;
    }

    std::vector<uint8_t> serialize() const {
        std::vector<uint8_t> frame;
        
        uint8_t firstByte = 0x00;
        if (fin) firstByte |= 0x80;
        firstByte |= (opcode & 0x0F);
        frame.push_back(firstByte);

        uint8_t secondByte = 0x00;
        if (masked) secondByte |= 0x80;

        if (payloadLength <= 125) {
            secondByte |= static_cast<uint8_t>(payloadLength);
            frame.push_back(secondByte);
        } else if (payloadLength <= 0xFFFF) {
            secondByte |= 126;
            frame.push_back(secondByte);
            frame.push_back(static_cast<uint8_t>((payloadLength >> 8) & 0xFF));
            frame.push_back(static_cast<uint8_t>(payloadLength & 0xFF));
        } else {
            secondByte |= 127;
            frame.push_back(secondByte);
            for (int i = 7; i >= 0; --i) {
                frame.push_back(static_cast<uint8_t>((payloadLength >> (i * 8)) & 0xFF));
            }
        }

        if (masked) {
            for (int i = 0; i < 4; ++i) {
                frame.push_back(static_cast<uint8_t>((maskingKey >> (i * 8)) & 0xFF));
            }
        }

        frame.insert(frame.end(), payload.begin(), payload.end());

        return frame;
    }

    static bool parse(const std::vector<uint8_t>& data, WebSocketFrame& frame, size_t& bytesParsed) {
        if (data.size() < 2) {
            bytesParsed = 0;
            return false;
        }

        frame.fin = (data[0] & 0x80) != 0;
        frame.opcode = static_cast<Opcode>(data[0] & 0x0F);
        frame.masked = (data[1] & 0x80) != 0;
        uint8_t initialLength = data[1] & 0x7F;

        size_t headerSize = 2;

        if (initialLength == 126) {
            if (data.size() < 4) {
                bytesParsed = 0;
                return false;
            }
            frame.payloadLength = (static_cast<uint16_t>(data[2]) << 8) | static_cast<uint16_t>(data[3]);
            headerSize = 4;
        } else if (initialLength == 127) {
            if (data.size() < 10) {
                bytesParsed = 0;
                return false;
            }
            frame.payloadLength = 0;
            for (int i = 0; i < 8; ++i) {
                frame.payloadLength |= (static_cast<uint64_t>(data[2 + i]) << ((7 - i) * 8));
            }
            headerSize = 10;
        } else {
            frame.payloadLength = initialLength;
        }

        if (frame.masked) {
            if (data.size() < headerSize + 4) {
                bytesParsed = 0;
                return false;
            }
            frame.maskingKey = 0;
            for (int i = 0; i < 4; ++i) {
                frame.maskingKey |= (static_cast<uint32_t>(data[headerSize + i]) << (i * 8));
            }
            headerSize += 4;
        }

        if (data.size() < headerSize + frame.payloadLength) {
            bytesParsed = 0;
            return false;
        }

        frame.payload.clear();
        frame.payload.reserve(static_cast<size_t>(frame.payloadLength));

        for (uint64_t i = 0; i < frame.payloadLength; ++i) {
            uint8_t byte = data[headerSize + static_cast<size_t>(i)];
            if (frame.masked) {
                byte ^= static_cast<uint8_t>((frame.maskingKey >> ((i % 4) * 8)) & 0xFF);
            }
            frame.payload.push_back(byte);
        }

        bytesParsed = headerSize + static_cast<size_t>(frame.payloadLength);
        return true;
    }
};

struct DrawPoint {
    int x;
    int y;
    int width;
    unsigned int color;

    DrawPoint(int x_, int y_, int width_, unsigned int color_)
        : x(x_), y(y_), width(width_), color(color_) {}

    std::string toJson() const {
        std::stringstream ss;
        ss << "{\"x\":" << x << ",\"y\":" << y << ",\"width\":" << width << ",\"color\":" << color << "}";
        return ss.str();
    }
};

struct ThreadParam {
    void* server;
    SOCKET socket;
};

class CanvasServer {
private:
    int port;
    SOCKET serverSocket;
    volatile bool running;
    std::vector<SOCKET> clients;
    CRITICAL_SECTION clientsMutex;
    std::vector<DrawPoint> drawHistory;
    CRITICAL_SECTION historyMutex;

    std::string readFile(const std::string& filename) {
        std::ifstream file(filename.c_str(), std::ios::in | std::ios::binary);
        if (!file) {
            return "";
        }
        std::string content;
        file.seekg(0, std::ios::end);
        content.resize(static_cast<size_t>(file.tellg()));
        file.seekg(0, std::ios::beg);
        file.read(&content[0], content.size());
        file.close();
        return content;
    }

    std::string getMimeType(const std::string& path) {
        if (path.find(".html") != std::string::npos || path.find(".htm") != std::string::npos) {
            return "text/html; charset=utf-8";
        } else if (path.find(".js") != std::string::npos) {
            return "application/javascript; charset=utf-8";
        } else if (path.find(".css") != std::string::npos) {
            return "text/css; charset=utf-8";
        }
        return "text/plain; charset=utf-8";
    }

    std::string buildHttpResponse(int statusCode, const std::string& statusText,
                                    const std::string& contentType, const std::string& body) {
        std::stringstream response;
        response << "HTTP/1.1 " << statusCode << " " << statusText << "\r\n";
        response << "Content-Type: " << contentType << "\r\n";
        response << "Content-Length: " << body.size() << "\r\n";
        response << "Connection: keep-alive\r\n";
        response << "Access-Control-Allow-Origin: *\r\n";
        response << "\r\n";
        response << body;
        return response.str();
    }

    bool caseInsensitiveContains(const std::string& str, const std::string& search) {
        if (search.size() > str.size()) return false;
        
        for (size_t i = 0; i <= str.size() - search.size(); ++i) {
            bool match = true;
            for (size_t j = 0; j < search.size(); ++j) {
                char c1 = (str[i + j] >= 'A' && str[i + j] <= 'Z') ? (str[i + j] + 32) : str[i + j];
                char c2 = (search[j] >= 'A' && search[j] <= 'Z') ? (search[j] + 32) : search[j];
                if (c1 != c2) {
                    match = false;
                    break;
                }
            }
            if (match) return true;
        }
        return false;
    }

    bool containsToken(const std::string& headerValue, const std::string& token) {
        size_t pos = 0;
        while (pos < headerValue.size()) {
            while (pos < headerValue.size() && (headerValue[pos] == ' ' || headerValue[pos] == '\t' || headerValue[pos] == ',')) {
                pos++;
            }
            size_t start = pos;
            while (pos < headerValue.size() && headerValue[pos] != ' ' && headerValue[pos] != '\t' && headerValue[pos] != ',') {
                pos++;
            }
            if (start < pos) {
                std::string currentToken = headerValue.substr(start, pos - start);
                if (caseInsensitiveContains(currentToken, token)) {
                    return true;
                }
            }
        }
        return false;
    }

    std::string getHeaderValue(const std::string& request, const std::string& headerName) {
        size_t headerPos = 0;
        while (headerPos < request.size()) {
            size_t lineEnd = request.find("\r\n", headerPos);
            if (lineEnd == std::string::npos) break;
            if (lineEnd == headerPos) break;
            
            std::string line = request.substr(headerPos, lineEnd - headerPos);
            size_t colonPos = line.find(':');
            if (colonPos != std::string::npos) {
                std::string name = line.substr(0, colonPos);
                if (caseInsensitiveContains(name, headerName)) {
                    size_t valueStart = colonPos + 1;
                    while (valueStart < line.size() && (line[valueStart] == ' ' || line[valueStart] == '\t')) {
                        valueStart++;
                    }
                    return line.substr(valueStart);
                }
            }
            headerPos = lineEnd + 2;
        }
        return "";
    }

    bool isWebSocketUpgrade(const std::string& request) {
        std::string upgradeHeader = getHeaderValue(request, "Upgrade");
        bool hasUpgradeHeader = caseInsensitiveContains(upgradeHeader, "websocket");
        
        std::string connectionHeader = getHeaderValue(request, "Connection");
        bool hasConnectionHeader = containsToken(connectionHeader, "upgrade");
        
        std::string keyHeader = getHeaderValue(request, "Sec-WebSocket-Key");
        bool hasKey = !keyHeader.empty();
        
        std::cout << "\n=== Checking WebSocket Upgrade ===\n";
        std::cout << "Upgrade header: [" << upgradeHeader << "]\n";
        std::cout << "Connection header: [" << connectionHeader << "]\n";
        std::cout << "Sec-WebSocket-Key header: [" << keyHeader << "]\n";
        std::cout << "Has Upgrade: " << (hasUpgradeHeader ? "Yes" : "No") << "\n";
        std::cout << "Has Connection Upgrade: " << (hasConnectionHeader ? "Yes" : "No") << "\n";
        std::cout << "Has Key: " << (hasKey ? "Yes" : "No") << "\n";
        std::cout << "================================\n\n";
        
        return hasUpgradeHeader && hasConnectionHeader && hasKey;
    }

    std::string computeWebSocketAccept(const std::string& key) {
        std::string combined = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        
        HCRYPTPROV hProv = 0;
        if (!CryptAcquireContextA(&hProv, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
            DWORD err = GetLastError();
            std::cerr << "CryptAcquireContext failed: " << err << "\n";
            return "";
        }

        HCRYPTHASH hHash = 0;
        if (!CryptCreateHash(hProv, CALG_SHA1, 0, 0, &hHash)) {
            DWORD err = GetLastError();
            std::cerr << "CryptCreateHash failed: " << err << "\n";
            CryptReleaseContext(hProv, 0);
            return "";
        }

        if (!CryptHashData(hHash, reinterpret_cast<const BYTE*>(combined.c_str()), 
                           static_cast<DWORD>(combined.length()), 0)) {
            DWORD err = GetLastError();
            std::cerr << "CryptHashData failed: " << err << "\n";
            CryptDestroyHash(hHash);
            CryptReleaseContext(hProv, 0);
            return "";
        }

        DWORD hashLen = 20;
        BYTE hashVal[20];
        if (!CryptGetHashParam(hHash, HP_HASHVAL, hashVal, &hashLen, 0)) {
            DWORD err = GetLastError();
            std::cerr << "CryptGetHashParam failed: " << err << "\n";
            CryptDestroyHash(hHash);
            CryptReleaseContext(hProv, 0);
            return "";
        }

        CryptDestroyHash(hHash);
        CryptReleaseContext(hProv, 0);

        DWORD base64Len = 0;
        if (!CryptBinaryToStringA(hashVal, 20, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, NULL, &base64Len)) {
            DWORD err = GetLastError();
            std::cerr << "CryptBinaryToString (size) failed: " << err << "\n";
            return "";
        }

        std::vector<char> base64Buffer(base64Len);
        if (!CryptBinaryToStringA(hashVal, 20, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &base64Buffer[0], &base64Len)) {
            DWORD err = GetLastError();
            std::cerr << "CryptBinaryToString failed: " << err << "\n";
            return "";
        }

        std::string result(&base64Buffer[0]);
        
        size_t newLinePos = result.find('\n');
        if (newLinePos != std::string::npos) {
            result = result.substr(0, newLinePos);
        }
        size_t crPos = result.find('\r');
        if (crPos != std::string::npos) {
            result = result.substr(0, crPos);
        }

        std::cout << "WebSocket Accept: " << result << "\n";
        return result;
    }

    std::string trim(const std::string& str) {
        size_t start = 0;
        while (start < str.size() && (str[start] == ' ' || str[start] == '\t')) {
            start++;
        }
        size_t end = str.size();
        while (end > start && (str[end - 1] == ' ' || str[end - 1] == '\t')) {
            end--;
        }
        return str.substr(start, end - start);
    }

    std::string buildWebSocketHandshake(const std::string& request) {
        std::cout << "\n=== WebSocket Handshake Request ===\n";
        std::cout << request.substr(0, request.find("\r\n\r\n")) << "\n";
        std::cout << "===================================\n\n";

        std::string key = getHeaderValue(request, "Sec-WebSocket-Key");
        key = trim(key);
        
        if (key.empty()) {
            std::cerr << "Error: Sec-WebSocket-Key header not found or empty\n";
            return "";
        }
        
        std::cout << "Extracted Sec-WebSocket-Key: [" << key << "]\n";

        std::string acceptKey = computeWebSocketAccept(key);
        if (acceptKey.empty()) {
            std::cerr << "Error: Failed to compute WebSocket Accept key\n";
            return "";
        }

        std::stringstream response;
        response << "HTTP/1.1 101 Switching Protocols\r\n";
        response << "Upgrade: websocket\r\n";
        response << "Connection: Upgrade\r\n";
        response << "Sec-WebSocket-Accept: " << acceptKey << "\r\n";
        response << "\r\n";

        std::cout << "WebSocket Handshake Response:\n";
        std::cout << response.str();
        std::cout << "===================================\n\n";

        return response.str();
    }

    void sendWebSocketFrame(SOCKET clientSocket, const WebSocketFrame& frame) {
        std::vector<uint8_t> frameData = frame.serialize();
        int totalSent = 0;
        while (totalSent < static_cast<int>(frameData.size())) {
            int sent = send(clientSocket, reinterpret_cast<const char*>(&frameData[totalSent]),
                           static_cast<int>(frameData.size() - totalSent), 0);
            if (sent == SOCKET_ERROR) {
                break;
            }
            totalSent += sent;
        }
    }

    std::string getHistoryJson() {
        EnterCriticalSection(&historyMutex);
        std::stringstream ss;
        ss << "{\"type\":\"history\",\"points\":[";
        for (size_t i = 0; i < drawHistory.size(); ++i) {
            if (i > 0) ss << ",";
            ss << drawHistory[i].toJson();
        }
        ss << "]}";
        std::string result = ss.str();
        LeaveCriticalSection(&historyMutex);
        return result;
    }

    void broadcastToAll(const std::string& message, SOCKET excludeSocket = INVALID_SOCKET) {
        WebSocketFrame frame = WebSocketFrame::createTextFrame(message);
        std::vector<uint8_t> frameData = frame.serialize();

        EnterCriticalSection(&clientsMutex);
        for (std::vector<SOCKET>::iterator it = clients.begin(); it != clients.end();) {
            if (*it != excludeSocket) {
                int totalSent = 0;
                while (totalSent < static_cast<int>(frameData.size())) {
                    int sent = send(*it, reinterpret_cast<const char*>(&frameData[totalSent]),
                                   static_cast<int>(frameData.size() - totalSent), 0);
                    if (sent == SOCKET_ERROR) {
                        break;
                    }
                    totalSent += sent;
                }
                ++it;
            } else {
                ++it;
            }
        }
        LeaveCriticalSection(&clientsMutex);
    }

public:
    void handleWebSocketConnection(SOCKET clientSocket) {
        std::cout << "WebSocket connection established\n";

        EnterCriticalSection(&clientsMutex);
        clients.push_back(clientSocket);
        LeaveCriticalSection(&clientsMutex);

        std::string historyMsg = getHistoryJson();
        WebSocketFrame historyFrame = WebSocketFrame::createTextFrame(historyMsg);
        sendWebSocketFrame(clientSocket, historyFrame);

        std::vector<uint8_t> buffer;
        buffer.reserve(BUFFER_SIZE);

        while (running) {
            char recvBuffer[BUFFER_SIZE];
            int recvResult = recv(clientSocket, recvBuffer, BUFFER_SIZE, 0);
            
            if (recvResult <= 0) {
                std::cout << "Client disconnected\n";
                break;
            }

            buffer.insert(buffer.end(), recvBuffer, recvBuffer + recvResult);

            while (!buffer.empty()) {
                WebSocketFrame frame;
                size_t bytesParsed = 0;

                if (!WebSocketFrame::parse(buffer, frame, bytesParsed)) {
                    break;
                }

                buffer.erase(buffer.begin(), buffer.begin() + bytesParsed);

                if (frame.opcode == WebSocketFrame::CLOSE) {
                    std::cout << "Client requested close\n";
                    WebSocketFrame closeFrame = WebSocketFrame::createCloseFrame();
                    sendWebSocketFrame(clientSocket, closeFrame);
                    goto cleanup;
                } else if (frame.opcode == WebSocketFrame::TEXT) {
                    std::string message(frame.payload.begin(), frame.payload.end());
                    std::cout << "Received: " << message << "\n";

                    if (message.find("\"type\":\"draw\"") != std::string::npos) {
                        int x = 0, y = 0, width = DEFAULT_LINE_WIDTH;
                        unsigned int color = 0x000000;

                        size_t xPos = message.find("\"x\":");
                        if (xPos != std::string::npos) {
                            xPos += 4;
                            x = atoi(message.substr(xPos).c_str());
                        }

                        size_t yPos = message.find("\"y\":");
                        if (yPos != std::string::npos) {
                            yPos += 4;
                            y = atoi(message.substr(yPos).c_str());
                        }

                        size_t wPos = message.find("\"width\":");
                        if (wPos != std::string::npos) {
                            wPos += 8;
                            width = atoi(message.substr(wPos).c_str());
                        }

                        size_t cPos = message.find("\"color\":");
                        if (cPos != std::string::npos) {
                            cPos += 8;
                            color = strtoul(message.substr(cPos).c_str(), NULL, 10);
                        }

                        DrawPoint point(x, y, width, color);
                        
                        EnterCriticalSection(&historyMutex);
                        drawHistory.push_back(point);
                        LeaveCriticalSection(&historyMutex);

                        std::stringstream ss;
                        ss << "{\"type\":\"draw\",\"x\":" << x << ",\"y\":" << y 
                           << ",\"width\":" << width << ",\"color\":" << color << "}";
                        
                        broadcastToAll(ss.str(), clientSocket);
                    } else if (message.find("\"type\":\"clear\"") != std::string::npos) {
                        EnterCriticalSection(&historyMutex);
                        drawHistory.clear();
                        LeaveCriticalSection(&historyMutex);
                        broadcastToAll("{\"type\":\"clear\"}", clientSocket);
                    }
                }
            }
        }

cleanup:
        EnterCriticalSection(&clientsMutex);
        for (std::vector<SOCKET>::iterator it = clients.begin(); it != clients.end(); ++it) {
            if (*it == clientSocket) {
                clients.erase(it);
                break;
            }
        }
        LeaveCriticalSection(&clientsMutex);
        closesocket(clientSocket);
    }

    void handleHttpRequest(SOCKET clientSocket, const std::string& request) {
        std::cout << "HTTP Request:\n" << request << "\n";

        size_t methodEnd = request.find(' ');
        if (methodEnd == std::string::npos) {
            std::string response = buildHttpResponse(400, "Bad Request", "text/plain", "Bad Request");
            send(clientSocket, response.c_str(), static_cast<int>(response.size()), 0);
            return;
        }

        std::string method = request.substr(0, methodEnd);
        size_t pathStart = methodEnd + 1;
        size_t pathEnd = request.find(' ', pathStart);
        
        if (pathEnd == std::string::npos) {
            std::string response = buildHttpResponse(400, "Bad Request", "text/plain", "Bad Request");
            send(clientSocket, response.c_str(), static_cast<int>(response.size()), 0);
            return;
        }

        std::string path = request.substr(pathStart, pathEnd - pathStart);
        
        if (path == "/" || path == "") {
            path = "/canvas.html";
        }

        if (path[0] == '/') {
            path = path.substr(1);
        }

        if (isWebSocketUpgrade(request)) {
            std::cout << "WebSocket upgrade request\n";
            std::string handshake = buildWebSocketHandshake(request);
            if (!handshake.empty()) {
                send(clientSocket, handshake.c_str(), static_cast<int>(handshake.size()), 0);
                handleWebSocketConnection(clientSocket);
                return;
            }
        }

        std::string content = readFile(path);
        
        if (content.empty()) {
            std::string response = buildHttpResponse(404, "Not Found", "text/plain", "File Not Found");
            send(clientSocket, response.c_str(), static_cast<int>(response.size()), 0);
            return;
        }

        std::string mimeType = getMimeType(path);
        std::string response = buildHttpResponse(200, "OK", mimeType, content);
        
        int totalSent = 0;
        while (totalSent < static_cast<int>(response.size())) {
            int sent = send(clientSocket, response.c_str() + totalSent,
                           static_cast<int>(response.size() - totalSent), 0);
            if (sent == SOCKET_ERROR) {
                std::cerr << "Send failed: " << WSAGetLastError() << "\n";
                break;
            }
            totalSent += sent;
        }
    }

    void handleClient(SOCKET clientSocket) {
        char buffer[BUFFER_SIZE];
        std::string request;

        while (running) {
            int recvResult = recv(clientSocket, buffer, BUFFER_SIZE, 0);
            
            if (recvResult <= 0) {
                break;
            }

            request.append(buffer, recvResult);

            if (request.find("\r\n\r\n") != std::string::npos) {
                handleHttpRequest(clientSocket, request);
                request.clear();
            }
        }

        closesocket(clientSocket);
    }

public:
    CanvasServer(int port_ = DEFAULT_PORT) 
        : port(port_), serverSocket(INVALID_SOCKET), running(false) {
        InitializeCriticalSection(&clientsMutex);
        InitializeCriticalSection(&historyMutex);
    }

    ~CanvasServer() {
        stop();
        DeleteCriticalSection(&clientsMutex);
        DeleteCriticalSection(&historyMutex);
    }

    bool start() {
        WSADATA wsaData;
        int result = WSAStartup(MAKEWORD(2, 2), &wsaData);
        if (result != 0) {
            std::cerr << "WSAStartup failed: " << result << "\n";
            return false;
        }

        serverSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (serverSocket == INVALID_SOCKET) {
            std::cerr << "socket failed: " << WSAGetLastError() << "\n";
            WSACleanup();
            return false;
        }

        int optval = 1;
        setsockopt(serverSocket, SOL_SOCKET, SO_REUSEADDR, 
                   reinterpret_cast<const char*>(&optval), sizeof(optval));

        sockaddr_in service;
        service.sin_family = AF_INET;
        service.sin_addr.s_addr = INADDR_ANY;
        service.sin_port = htons(port);

        result = bind(serverSocket, reinterpret_cast<sockaddr*>(&service), sizeof(service));
        if (result == SOCKET_ERROR) {
            std::cerr << "bind failed: " << WSAGetLastError() << "\n";
            closesocket(serverSocket);
            WSACleanup();
            return false;
        }

        result = listen(serverSocket, SOMAXCONN);
        if (result == SOCKET_ERROR) {
            std::cerr << "listen failed: " << WSAGetLastError() << "\n";
            closesocket(serverSocket);
            WSACleanup();
            return false;
        }

        running = true;
        std::cout << "Server started on port " << port << "\n";
        std::cout << "Open http://localhost:" << port << " in your browser\n";
        std::cout << "Press Ctrl+C to stop server\n\n";

        while (running) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(serverSocket, &readSet);

            timeval timeout;
            timeout.tv_sec = 1;
            timeout.tv_usec = 0;

            int selectResult = select(0, &readSet, NULL, NULL, &timeout);
            
            if (selectResult == SOCKET_ERROR) {
                std::cerr << "select failed: " << WSAGetLastError() << "\n";
                continue;
            }

            if (selectResult > 0 && FD_ISSET(serverSocket, &readSet)) {
                SOCKET clientSocket = accept(serverSocket, NULL, NULL);
                
                if (clientSocket == INVALID_SOCKET) {
                    std::cerr << "accept failed: " << WSAGetLastError() << "\n";
                    continue;
                }

                std::cout << "New connection accepted\n";
                
                ThreadParam* param = new ThreadParam();
                param->server = this;
                param->socket = clientSocket;

                uintptr_t threadHandle = _beginthreadex(
                    NULL,
                    0,
                    &CanvasServer::threadProc,
                    param,
                    0,
                    NULL
                );

                if (threadHandle == 0) {
                    std::cerr << "Failed to create thread\n";
                    closesocket(clientSocket);
                    delete param;
                } else {
                    CloseHandle(reinterpret_cast<HANDLE>(threadHandle));
                }
            }
        }

        return true;
    }

    static unsigned int __stdcall threadProc(void* param) {
        ThreadParam* tp = static_cast<ThreadParam*>(param);
        CanvasServer* server = static_cast<CanvasServer*>(tp->server);
        SOCKET socket = tp->socket;
        delete tp;
        
        server->handleClient(socket);
        return 0;
    }

    void stop() {
        running = false;
        
        EnterCriticalSection(&clientsMutex);
        for (size_t i = 0; i < clients.size(); ++i) {
            closesocket(clients[i]);
        }
        clients.clear();
        LeaveCriticalSection(&clientsMutex);

        if (serverSocket != INVALID_SOCKET) {
            closesocket(serverSocket);
            serverSocket = INVALID_SOCKET;
        }

        WSACleanup();
        std::cout << "Server stopped\n";
    }
};

BOOL WINAPI ConsoleHandler(DWORD fdwCtrlType) {
    switch (fdwCtrlType) {
        case CTRL_C_EVENT:
        case CTRL_CLOSE_EVENT:
            std::cout << "\nShutting down server...\n";
            return TRUE;
        default:
            return FALSE;
    }
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);

    std::cout << "=====================================\n";
    std::cout << "Shared Canvas Server\n";
    std::cout << "=====================================\n\n";

    int port = DEFAULT_PORT;
    
    CanvasServer server(port);
    
    if (!server.start()) {
        std::cerr << "Failed to start server\n";
        return 1;
    }

    return 0;
}
