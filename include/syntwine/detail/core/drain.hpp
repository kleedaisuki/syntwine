#pragma once

namespace syntwine {

// Releasing the last root of a persistent graph must not unwind its edges on
// the caller's stack. The final owner can reuse the dying node as a queue link.
struct Drain {
    template <class T>
    void
    operator()(const T* node) const noexcept {
        static thread_local const T* pending = nullptr;
        static thread_local bool draining = false;
        node->next_free = pending;
        pending = node;
        if (draining)
            return;
        draining = true;
        while (pending) {
            const auto* item = pending;
            pending = item->next_free;
            delete item;
        }
        draining = false;
    }
};

} // namespace syntwine
