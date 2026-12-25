// What reading through Tor needs beyond a proxy: the check built into an onion address, and looking
// a name up through Tor so that a private address behind it is refused before anything is asked.
#pragma once
#include <string>

namespace ghn {

// The name's own checksum and version, for the address itself or a name below it.
bool is_onion_v3(const std::string& host);

// Asks the Tor at `proxy` (socks5h://127.0.0.1:PORT) for the address of `host`, on the circuit that
// `user` and `password` name. Throws FetchError: "tor: ..." when Tor does not answer.
std::string tor_resolve(const std::string& proxy, const std::string& user, const std::string& password,
                        const std::string& host, double seconds);

}  // namespace ghn
