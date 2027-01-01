// Conflict-safe TPS bypass: the switch, the conflict checks and the step count; the patched place is in platform/.

#include "tps_bypass.hpp"

#include "log.hpp"
#include "platform/platform.hpp"

#include <Geode/Geode.hpp>
#include <Geode/loader/Hook.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

using namespace geode::prelude;

namespace ap::tps_bypass {

    namespace {
        constexpr double kVanillaTps = 240.0;
        constexpr double kTpsEpsilon = 1e-6;
        constexpr double kMinTps = 10.0;
        constexpr double kMaxTps = 10000.0;

        constexpr std::array<char const*, 3> kKnownConflictMods = {
            "eclipse.eclipse-menu",
            "syzzi.click_between_frames",
            "zilko.xdbot",
        };

        std::mutex s_mx;
        bool s_initialized = false;
        std::atomic<bool> s_active{false};
        std::atomic<double> s_activeTps{kVanillaTps};
        std::atomic<bool> s_conflict{false};
        std::string s_conflictReason;

        alignas(4) std::atomic<uint32_t> s_expectedSteps{1};
        static_assert(sizeof(s_expectedSteps) == sizeof(uint32_t), "s_expectedSteps must be 4 bytes for patched mov edi, [rax]");

        thread_local bool tl_drivingUpdate = false;
        thread_local int tl_drivingSteps = 1;
        thread_local double tl_drivingTps = kVanillaTps;

        int s_askedSteps = 1;
        int s_wrongCounts = 0;
        bool s_switchedOff = false;
        Patch* s_patch = nullptr;

        double clampTps(double tps) {
            if (!std::isfinite(tps)) return kVanillaTps;
            return std::clamp(tps, kMinTps, kMaxTps);
        }

        bool needsPatch(double targetTps, bool enabled) {
            return enabled && std::abs(clampTps(targetTps) - kVanillaTps) >= kTpsEpsilon;
        }

        std::string loadedConflictModsText() {
            std::string found;
            auto* loader = Loader::get();
            if (!loader) return found;
            for (char const* id : kKnownConflictMods) {
                if (loader->getLoadedMod(id)) {
                    if (!found.empty()) found += ", ";
                    found += id;
                }
            }
            return found;
        }

        uintptr_t patchOffset() { return reinterpret_cast<uintptr_t>(platform::stepCountAddress()) - geode::base::get(); }

        void setConflictLocked(std::string reason) {
            s_conflictReason = std::move(reason);
            s_conflict.store(true, std::memory_order_release);
            s_active.store(false, std::memory_order_release);
            s_activeTps.store(kVanillaTps, std::memory_order_release);
        }

        void clearConflictLocked() {
            s_conflictReason.clear();
            s_conflict.store(false, std::memory_order_release);
        }

        void disablePatchLocked() {
            if (s_patch && s_patch->isEnabled()) {
                auto res = s_patch->disable();
                if (!res) {
                    Log::printf("tps bypass: failed to disable patch: {}", res.unwrapErr().toString());
                } else {
                    Log::print("tps bypass: disabled (restored vanilla 240 TPS step loop)");
                }
            }
            s_active.store(false, std::memory_order_release);
            s_activeTps.store(kVanillaTps, std::memory_order_release);
            s_expectedSteps.store(platform::stepCountBits(1), std::memory_order_relaxed);
        }

        void applyLocked(double targetTps, bool enabled, bool startupLog) {
            double const clamped = clampTps(targetTps);
            bool const wantPatch = needsPatch(clamped, enabled);
            std::string const loadedMods = loadedConflictModsText();

            if (std::string const& problem = platform::stepCountProblem(); !problem.empty() || s_switchedOff) {
                disablePatchLocked();
                if (wantPatch || startupLog) Log::printf("tps bypass: off, {}", s_switchedOff ? s_conflictReason : problem);
                return;
            }

            if (!wantPatch) {
                disablePatchLocked();
                // Probe vanilla bytes on startup so diagnostics clearly show external mod state.
                if (startupLog) {
                    size_t firstDiff = 0;
                    if (!platform::stepCountIntact(&firstDiff)) {
                        std::string const detail = fmt::format(
                            "external patch detected at 0x{:x} (offset +0x{:x}{})",
                            patchOffset() + firstDiff,
                            firstDiff,
                            loadedMods.empty() ? std::string() : fmt::format("; loaded: {}", loadedMods));
                        setConflictLocked(detail);
                        Log::printf("tps bypass: idle (240 TPS); {}", detail);
                    } else {
                        clearConflictLocked();
                        Log::printf("tps bypass: ready (vanilla GD 2.2091 bytes verified at 0x{:x}; disabled at {}){}",
                                    patchOffset(),
                                    enabled ? "240 TPS" : "off",
                                    loadedMods.empty() ? std::string() : fmt::format(" [mods loaded: {}]", loadedMods));
                    }
                } else if (!s_patch) {
                    clearConflictLocked();
                }
                return;
            }

            // Already enabled with our patch: just update the target TPS.
            if (s_patch && s_patch->isEnabled()) {
                s_activeTps.store(clamped, std::memory_order_release);
                s_active.store(true, std::memory_order_release);
                clearConflictLocked();
                Log::printf("tps bypass: updated target TPS to {:g}", clamped);
                return;
            }

            // Re-verify vanilla bytes before creating or enabling our patch.
            size_t firstDiff = 0;
            if (!platform::stepCountIntact(&firstDiff)) {
                std::string const site = fmt::format("offset +0x{:x}", firstDiff);
                std::string const reason = fmt::format(
                    "bytes modified at 0x{:x} ({}{}) - deferring to external mod",
                    patchOffset() + firstDiff,
                    site,
                    loadedMods.empty() ? std::string() : fmt::format("; loaded: {}", loadedMods));
                setConflictLocked(reason);
                Log::printf("tps bypass: WARNING {}", reason);
                return;
            }

            if (!s_patch) {
                auto patch = Patch::create(platform::stepCountAddress(), platform::stepCountPatch(&s_expectedSteps));
                if (!patch) {
                    setConflictLocked("failed to create Geode patch object");
                    Log::print("tps bypass: WARNING failed to create patch object; deferring");
                    return;
                }
                patch->setAutoEnable(false);
                auto claimed = Mod::get()->claimPatch(std::move(patch));
                if (!claimed) {
                    std::string const reason = fmt::format(
                        "failed to claim patch ({}) - deferring",
                        claimed.unwrapErr());
                    setConflictLocked(reason);
                    Log::printf("tps bypass: WARNING {}", reason);
                    return;
                }
                s_patch = claimed.unwrap();
            }

            auto enabledRes = s_patch->enable();
            if (!enabledRes) {
                std::string const reason = fmt::format(
                    "patch conflict ({}) - deferring",
                    enabledRes.unwrapErr().toString());
                setConflictLocked(reason);
                Log::printf("tps bypass: WARNING {}", reason);
                return;
            }

            clearConflictLocked();
            s_expectedSteps.store(platform::stepCountBits(1), std::memory_order_relaxed);
            s_activeTps.store(clamped, std::memory_order_release);
            s_active.store(true, std::memory_order_release);
            Log::printf("tps bypass: enabled at {:g} TPS (vanilla bytes verified at 0x{:x}){}",
                        clamped,
                        patchOffset(),
                        loadedMods.empty() ? std::string() : fmt::format(" [mods loaded: {}]", loadedMods));
        }
    }

    void init(double targetTps, bool enabled) {
        std::lock_guard<std::mutex> lock(s_mx);
        s_initialized = true;
        applyLocked(targetTps, enabled, true);
    }

    void sync(double targetTps, bool enabled) {
        std::lock_guard<std::mutex> lock(s_mx);
        if (!s_initialized) return;
        applyLocked(targetTps, enabled, false);
    }

    bool isInitialized() {
        std::lock_guard<std::mutex> lock(s_mx);
        return s_initialized;
    }

    bool isActive() {
        return s_active.load(std::memory_order_acquire);
    }

    double activeTps() {
        return s_activeTps.load(std::memory_order_acquire);
    }

    bool conflictDetected() {
        return s_conflict.load(std::memory_order_acquire);
    }

    std::string conflictReason() {
        std::lock_guard<std::mutex> lock(s_mx);
        return s_conflictReason;
    }

    void setExpectedSteps(int steps) {
        s_askedSteps = std::max(1, steps);
        s_expectedSteps.store(platform::stepCountBits(static_cast<uint32_t>(s_askedSteps)), std::memory_order_relaxed);
    }

    void checkPlayedSteps(int played) {
        if (!isActive()) return;
        if (played == s_askedSteps) {
            s_wrongCounts = 0;
            return;
        }
        if (++s_wrongCounts < 3) return;
        std::lock_guard<std::mutex> lock(s_mx);
        Log::printf("tps bypass: WARNING the game played {} steps instead of {}", played, s_askedSteps);
        s_switchedOff = true;
        disablePatchLocked();
        setConflictLocked("the game did not play the asked number of steps");
    }

    bool consumeDrivenStep(int& outSteps, double& outTps) {
        if (!tl_drivingUpdate) return false;
        tl_drivingUpdate = false;
        outSteps = tl_drivingSteps;
        outTps = tl_drivingTps;
        return true;
    }

    DrivenStepScope::DrivenStepScope(int steps, double tps) {
        if (!isActive()) return;
        m_engaged = true;
        m_prevActive = tl_drivingUpdate;
        m_prevSteps = tl_drivingSteps;
        m_prevTps = tl_drivingTps;
        tl_drivingUpdate = true;
        tl_drivingSteps = std::max(1, steps);
        tl_drivingTps = (std::isfinite(tps) && tps > 0.0) ? tps : activeTps();
        setExpectedSteps(tl_drivingSteps);
    }

    DrivenStepScope::~DrivenStepScope() {
        if (!m_engaged) return;
        tl_drivingUpdate = m_prevActive;
        tl_drivingSteps = m_prevSteps;
        tl_drivingTps = m_prevTps;
    }

}
