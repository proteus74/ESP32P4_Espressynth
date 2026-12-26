#pragma once

#include <atomic>

/// Settings that go to flash only in an output pause: a flash write can stall both cores, audible as a dropout.
/// A feature registers a function that writes if something changed. Feature::Midi::save_if_changed()
/// (midi_settings.hpp) runs them: in an output pause and before a deliberate restart.
namespace Feature::DeferredSave {

using Writer = void (*)();
constexpr int kMaxWriters = 8;

namespace detail {
inline Writer s_writers[kMaxWriters] = {};
inline std::atomic<int> s_count{0};
} // namespace detail

/** @brief Registers a writer once, at start. It must be cheap when nothing changed. */
inline void add(Writer writer) {
    const int index = detail::s_count.load();
    for (int i = 0; i < index; ++i) {
        if (detail::s_writers[i] == writer) return;
    }
    if (index >= kMaxWriters) return;
    detail::s_writers[index] = writer;
    detail::s_count.store(index + 1);
}

inline void run() {
    const int count = detail::s_count.load();
    for (int i = 0; i < count; ++i) detail::s_writers[i]();
}

} // namespace Feature::DeferredSave
