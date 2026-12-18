// Nova shim: backend of shim/util/log.h.
#include <util/log.h>
#include <cstdio>
#include <cstdlib>
#include <mutex>
namespace nova_log {
int level() {
    static int lvl = [] { const char *e = std::getenv("NOVA_SHADER_LOG"); return e ? std::atoi(e) : 3; }();
    return lvl;
}
void write(int lvl, const std::string &msg) {
    static std::mutex m;
    static const char *names[] = { "trace", "debug", "info", "warn", "error", "critical" };
    std::lock_guard<std::mutex> g(m);
    std::fprintf(stderr, "[vita3k-shader %s] %s\n", names[lvl < 0 ? 0 : lvl > 5 ? 5 : lvl], msg.c_str());
}
} // namespace nova_log
