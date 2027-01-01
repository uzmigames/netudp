#ifndef NETUDP_RATE_LIMITER_H
#define NETUDP_RATE_LIMITER_H

/**
 * @file rate_limiter.h
 * @brief Per-IP token bucket rate limiter (spec 05 REQ-05.6).
 *
 * Applied BEFORE any token processing. If bucket empty, packet is
 * silently dropped (no response — prevents amplification).
 */

#include "../core/hash_map.h"
#include "../core/address.h"
#include "../profiling/profiler.h"
#include <netudp/netudp_types.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace netudp {

class RateLimiter {
public:
    static constexpr int RATE  = 60;   /* packets/sec */
    static constexpr int BURST = 10;
    static constexpr int SETS  = 1024;
    static constexpr int WAYS  = 4;

    /**
     * Check if a packet from this address should be allowed.
     * Returns true if allowed, false if rate-limited (drop silently).
     *
     * An address lives in one of the WAYS places of its set. A new one takes the place that was quiet the
     * longest: a flood from many addresses can push others out, who then begin again with a full burst.
     */
    bool allow(const netudp_address_t* addr, double now) {
        NETUDP_ZONE("ratelimit::allow");
        const AddressKey key = make_key(addr);
        Bucket (&set)[WAYS] = buckets_[FNV1aHash::hash(&key, sizeof(key)) % SETS];

        Bucket* quietest = &set[0];
        for (Bucket& bucket : set) {
            if (bucket.used && std::memcmp(&bucket.key, &key, sizeof(key)) == 0) {
                const double elapsed = (std::max)(now - bucket.last_time, 0.0);
                bucket.tokens = (std::min)(bucket.tokens + RATE * elapsed, static_cast<double>(BURST));
                bucket.last_time = now;
                if (bucket.tokens < 1.0) {
                    return false;
                }
                bucket.tokens -= 1.0;
                return true;
            }
            if (quietest->used && (!bucket.used || bucket.last_time < quietest->last_time)) {
                quietest = &bucket;
            }
        }

        quietest->key = key;
        quietest->tokens = static_cast<double>(BURST - 1); /* Consume one for this packet */
        quietest->last_time = now;
        quietest->used = true;
        return true;
    }

private:
    /* Compact address key: type(1) + data(16) + port(2) = 19 bytes, padded to 20 */
    struct AddressKey {
        uint8_t bytes[20] = {};
    };

    struct Bucket {
        AddressKey key;
        bool       used = false;
        double     tokens = 0.0;
        double     last_time = 0.0;
    };

    static AddressKey make_key(const netudp_address_t* addr) {
        AddressKey key = {};
        key.bytes[0] = addr->type;
        int data_len = address_data_len(addr);
        std::memcpy(key.bytes + 1, &addr->data, static_cast<size_t>(data_len));
        std::memcpy(key.bytes + 17, &addr->port, 2);
        return key;
    }

    Bucket buckets_[SETS][WAYS];
};

} // namespace netudp

#endif /* NETUDP_RATE_LIMITER_H */
