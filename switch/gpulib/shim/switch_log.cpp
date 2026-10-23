// gow3 (Switch): logging and assertion handling for the shader library. Messages from warning up
// go to the runtime's log callback; a failed assertion throws, so one bad shader is reported by
// gow3_shader_translate instead of stopping the game.
#include <stdexcept>
#include <string>
#include "common/assert.h"
#include "common/logging/log.h"

namespace {
thread_local std::string t_last_message;
void (*g_sink)(const char*) = nullptr;
} // namespace

extern "C" void gow3_shader_set_log(void (*sink)(const char*)) {
    g_sink = sink;
}

const char* gow3_shader_last_message() {
    return t_last_message.c_str();
}

namespace Common::Log {
bool ShouldLog(Level level) {
    return level >= Level::warn;
}
void Write(std::string_view log_class, Level level, const char* file, int line, const char* function,
           std::string&& message) {
    (void)file;
    (void)line;
    t_last_message = std::string(log_class) + " " + function + ": " + message;
    if (g_sink && level >= Level::err) g_sink(t_last_message.c_str());
}
} // namespace Common::Log

void assert_fail_impl() {
    throw std::runtime_error(t_last_message.empty() ? "assertion failed" : t_last_message);
}

[[noreturn]] void unreachable_impl() {
    throw std::runtime_error("unreachable: " + t_last_message);
}

void assert_fail_debug_msg(const char* msg) {
    t_last_message = msg;
    assert_fail_impl();
}
