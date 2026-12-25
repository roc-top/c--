#ifndef cminus_backend_PhaseTiming_h
#define cminus_backend_PhaseTiming_h

#include <chrono>
#include <cstdint>
#include <map>
#include <ostream>
#include <string>

namespace backend {

// Optional backend phase timing, enabled by --time-phases. It is a process-wide
// accumulator because the compiler runs one translation unit at a time and the
// backend has no worker threads. Disabled scopes do only one load and branch.
class PhaseTiming {
public:
    static bool enabled() { return enabledFlag(); }
    static void setEnabled(bool value) { enabledFlag() = value; }
    static void reset() { totals().clear(); }

    static void add(const char* name, uint64_t nanoseconds) {
        totals()[name] += nanoseconds;
    }

    static void report(std::ostream& out) {
        if (totals().empty()) return;
        static const char* order[] = {
            "mid-end",
            "ir-translate",
            "machine-passes",
            "register-allocation",
            "instruction-selection",
            "mc-encoding",
            "object-write",
        };
        out << "c-- phase timing (ms):\n";
        for (const char* name : order) {
            auto it = totals().find(name);
            if (it == totals().end()) continue;
            out << "  " << name << " " << (it->second / 1000000.0) << "\n";
        }
        for (const auto& entry : totals()) {
            bool listed = false;
            for (const char* name : order) {
                if (entry.first == name) {
                    listed = true;
                    break;
                }
            }
            if (!listed)
                out << "  " << entry.first << " " << (entry.second / 1000000.0) << "\n";
        }
    }

    class Scope {
    public:
        explicit Scope(const char* name) : name_(name), active_(PhaseTiming::enabled()) {
            if (active_) start_ = Clock::now();
        }
        ~Scope() {
            if (!active_) return;
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start_).count();
            PhaseTiming::add(name_, static_cast<uint64_t>(elapsed));
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        using Clock = std::chrono::steady_clock;
        const char* name_;
        Clock::time_point start_{};
        bool active_ = false;
    };

private:
    static bool& enabledFlag() {
        static bool value = false;
        return value;
    }
    static std::map<std::string, uint64_t>& totals() {
        static std::map<std::string, uint64_t> value;
        return value;
    }
};

} // namespace backend

#endif
