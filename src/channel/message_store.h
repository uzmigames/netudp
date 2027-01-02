#ifndef NETUDP_MESSAGE_STORE_H
#define NETUDP_MESSAGE_STORE_H

/**
 * @file message_store.h
 * @brief Places for the bytes of the messages of one connection.
 *
 * A queue has room for hundreds of messages, a quiet player uses a few. The places are taken in
 * blocks when they are needed and used again, so a connection costs what it really holds.
 * Not thread-safe: one thread at a time works on a connection.
 */

#include <netudp/netudp_types.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace netudp {

class MessageStore;

/** Gives a place back to its store, or to the heap when it came from there (store null). */
struct ReturnPlace {
    MessageStore* store = nullptr;
    inline void operator()(uint8_t* place) const;
};

using MessagePlace = std::unique_ptr<uint8_t[], ReturnPlace>;

class MessageStore {
public:
    static constexpr int BLOCK_PLACES = 16;

    MessageStore() = default;
    MessageStore(const MessageStore&) = delete;
    MessageStore& operator=(const MessageStore&) = delete;
    ~MessageStore() { free_blocks(); }

    /** True when take() will find a place. Takes a block from the heap when all are in use. */
    bool ready() {
        if (free_ != nullptr) {
            return true;
        }
        Block* block = new (std::nothrow) Block;
        if (block == nullptr) {
            return false;
        }
        block->next = blocks_;
        blocks_ = block;
        for (Place& place : block->places) {
            push(&place);
        }
        return true;
    }

    /** NETUDP_MTU bytes, not cleared. Null when there is no memory. */
    MessagePlace take() {
        if (!ready()) {
            return nullptr;
        }
        Place* place = free_;
        free_ = place->next;
        ++used_;
        return MessagePlace(place->bytes, ReturnPlace{this});
    }

    /** Free the memory. A message that is still held keeps it until the next call. */
    void release() {
        if (used_ == 0) {
            free_blocks();
        }
    }

private:
    friend struct ReturnPlace;

    union Place {
        Place*  next;
        uint8_t bytes[NETUDP_MTU];
    };

    struct Block {
        Block* next;
        Place  places[BLOCK_PLACES];
    };

    void push(Place* place) {
        place->next = free_;
        free_ = place;
    }

    void give_back(uint8_t* bytes) {
        push(reinterpret_cast<Place*>(bytes)); /* bytes is the start of its union */
        --used_;
    }

    void free_blocks() {
        while (blocks_ != nullptr) {
            Block* next = blocks_->next;
            delete blocks_;
            blocks_ = next;
        }
        free_ = nullptr;
    }

    Block* blocks_ = nullptr;
    Place* free_ = nullptr;
    int    used_ = 0;
};

inline void ReturnPlace::operator()(uint8_t* place) const {
    if (store != nullptr) {
        store->give_back(place);
    } else {
        delete[] place;
    }
}

/** A copy of the bytes of a message: in the store up to NETUDP_MTU, on the heap above it or without a store.
 *  Null when there is no memory. */
inline MessagePlace copy_message(MessageStore* store, const uint8_t* source, int len) {
    MessagePlace place = (store != nullptr && len <= NETUDP_MTU)
        ? store->take()
        : MessagePlace(new (std::nothrow) uint8_t[static_cast<size_t>(len)]);
    if (place != nullptr) {
        std::memcpy(place.get(), source, static_cast<size_t>(len));
    }
    return place;
}

} // namespace netudp

#endif /* NETUDP_MESSAGE_STORE_H */
