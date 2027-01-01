#ifndef NETUDP_TOKEN_REPLAY_H
#define NETUDP_TOKEN_REPLAY_H

/**
 * @file token_replay.h
 * @brief Remembers from which address each connect token was used, until the token expires.
 *
 * It has no limit of its own: only tokens signed with the private key come here, so the number of
 * entries is the number of tokens that were given out and have not expired.
 */

#include "../core/address.h"

#include <cstdint>
#include <iterator>
#include <unordered_map>

namespace netudp {

class TokenReplayGuard {
public:
    /** False when another address has used the token already. */
    bool may_use(uint64_t fingerprint, const netudp_address_t& from) const {
        auto it = used_.find(fingerprint);
        return it == used_.end() || netudp_address_equal(&it->second.address, &from) != 0;
    }

    void record(uint64_t fingerprint, const netudp_address_t& from, uint64_t expire_time) {
        used_[fingerprint] = Use{from, expire_time};
    }

    /** An expired token is refused before this guard is asked, so its entry can go. */
    void remove_expired(uint64_t now) {
        for (auto it = used_.begin(); it != used_.end();) {
            it = (now >= it->second.expire_time) ? used_.erase(it) : std::next(it);
        }
    }

    int size() const { return static_cast<int>(used_.size()); }
    void clear() { used_.clear(); }

private:
    struct Use {
        netudp_address_t address;
        uint64_t         expire_time;
    };
    std::unordered_map<uint64_t, Use> used_;
};

} // namespace netudp

#endif /* NETUDP_TOKEN_REPLAY_H */
