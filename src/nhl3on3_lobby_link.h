// The game's lobby connection, kept alive across network trouble; see
// nhl3on3_lobby_link.cpp.
#pragma once

#include <cstdint>

namespace nhl3on3::lobby_link {

// The local port that stands in for the lobby server's `ip`:`port` (host
// byte order); 0 if it could not be opened.
uint16_t LocalPort(uint32_t ip, uint16_t port);

// The network changed or came back: connections to the server start over
// rather than wait for TCP to notice.
void Reconnect();

}  // namespace nhl3on3::lobby_link
