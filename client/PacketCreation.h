#ifndef PACKETCREATION_H
#define PACKETCREATION_H

#include "Socket.h"
#include "BoardStructs.h"

using namespace std;
using json = nlohmann::json;

constexpr size_t HEADER_SIZE = 5; // 5 byte header: 1-byte msgType, 4-byte payloadLength
constexpr size_t MAX_PAYLOAD_SIZE = MAX_PACKET_PAYLOAD_BYTES; // 10 MiB max payload

bool sendPacket(SocketHandle sock, uint8_t msgType, const string& payloadStr);

void sendError(SocketHandle sock, int errCode, const string& errorMsg);

void createPacket(OpCode opcode, const json& payload);

void heartBeatPacket(SocketHandle sock);

void moveCardPacket(SocketHandle sock,uint32_t cardID, float x, float y, float width, float height);

//overload for moveCardPacket with zIndex]
void moveCardPacket(SocketHandle sock, uint32_t cardID, float x, float y, uint32_t zIndex, float width, float height);

void editTextPacket(SocketHandle sock, uint32_t cardID, const string& text);

void createCardPacket(SocketHandle sock, float x, float y, float width, float height, const string& text);

//unsure if mediaURL needs its own overload
void createCardPacket(SocketHandle sock, float x, float y, float width, float height, const string& text, const string& mediaURL);

void disconnectPacket(SocketHandle sock);

void deleteCardPacket(SocketHandle sock, uint32_t cardID);


#endif
