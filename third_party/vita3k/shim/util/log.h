// Nova shim replacing Vita3K's util/log.h (spdlog + boost): fmt-formatted messages to stderr.
// Level from NOVA_SHADER_LOG (0 trace .. 5 critical; default 3 = warnings and errors).
#pragma once
#include <fmt/format.h>
#include <atomic>
#include <cassert> // Vita3K's log.h pulled this in transitively (via util/fs.h)
#include <concepts>
#include <string>
#include <type_traits>
#include <utility>

namespace nova_log {
int level();
void write(int lvl, const std::string &msg);
// spdlog accepts either a format string + args or a single runtime string
template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string>
std::string format(S &&s) { return s; }
template <typename... A>
std::string format(fmt::format_string<A...> f, A &&...a) { return fmt::format(f, std::forward<A>(a)...); }
}

#define NOVA_LOG_AT(lvl, ...) ((lvl) >= nova_log::level() ? nova_log::write((lvl), nova_log::format(__VA_ARGS__)) : static_cast<void>(0))
#define LOG_TRACE(...) NOVA_LOG_AT(0, __VA_ARGS__)
#define LOG_DEBUG(...) NOVA_LOG_AT(1, __VA_ARGS__)
#define LOG_INFO(...) NOVA_LOG_AT(2, __VA_ARGS__)
#define LOG_WARN(...) NOVA_LOG_AT(3, __VA_ARGS__)
#define LOG_ERROR(...) NOVA_LOG_AT(4, __VA_ARGS__)
#define LOG_CRITICAL(...) NOVA_LOG_AT(5, __VA_ARGS__)

#define LOG_IF(log_function, flag, ...) ((flag) ? log_function(__VA_ARGS__) : static_cast<void>(0))
#define LOG_TRACE_IF(flag, ...) LOG_IF(LOG_TRACE, flag, __VA_ARGS__)
#define LOG_DEBUG_IF(flag, ...) LOG_IF(LOG_DEBUG, flag, __VA_ARGS__)
#define LOG_INFO_IF(flag, ...) LOG_IF(LOG_INFO, flag, __VA_ARGS__)
#define LOG_WARN_IF(flag, ...) LOG_IF(LOG_WARN, flag, __VA_ARGS__)
#define LOG_ERROR_IF(flag, ...) LOG_IF(LOG_ERROR, flag, __VA_ARGS__)
#define LOG_CRITICAL_IF(flag, ...) LOG_IF(LOG_CRITICAL, flag, __VA_ARGS__)

#define LOG_ONCE(log_function, ...)         \
    do {                                    \
        static std::atomic_flag has_logged; \
        if (!has_logged.test_and_set())     \
            log_function(__VA_ARGS__);      \
    } while (0)
#define LOG_TRACE_ONCE(...) LOG_ONCE(LOG_TRACE, __VA_ARGS__)
#define LOG_DEBUG_ONCE(...) LOG_ONCE(LOG_DEBUG, __VA_ARGS__)
#define LOG_INFO_ONCE(...) LOG_ONCE(LOG_INFO, __VA_ARGS__)
#define LOG_WARN_ONCE(...) LOG_ONCE(LOG_WARN, __VA_ARGS__)
#define LOG_ERROR_ONCE(...) LOG_ONCE(LOG_ERROR, __VA_ARGS__)
#define LOG_CRITICAL_ONCE(...) LOG_ONCE(LOG_CRITICAL, __VA_ARGS__)

template <typename T>
std::string log_hex(T val) {
    return fmt::format("0x{:X}", static_cast<std::make_unsigned_t<T>>(val));
}
template <typename T>
std::string log_hex_full(T val) {
    return fmt::format("0x{:0{}X}", static_cast<std::make_unsigned_t<T>>(val), sizeof(T) * 2);
}
