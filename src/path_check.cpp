// Self-check of the simulator: see path_check.hpp.

#include "../sim/thread.hpp"
#include "path_check.hpp"

#include "engine.hpp"
#include "log.hpp"
#include "paths.hpp"
#include "platform/platform.hpp"
#include "settings.hpp"
#include "simplanner.hpp"

#include "../sim/game_build.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <ctime>
#include <fstream>
#include <thread>

using namespace geode::prelude;

namespace ap {

    namespace {
        constexpr size_t kMaxTicks = 400000;
        constexpr int kMinTicks = 60;
        constexpr double kSecondsAround = 3.0;
        constexpr float kLeft = 0.01f;  // this far apart is a different path, less is a rounding difference

        std::atomic<bool> s_comparing{false};

        char modeOf(PlayerObject* p) {
            if (p->m_isShip) return 'S';
            if (p->m_isBall) return 'B';
            if (p->m_isBird) return 'U';
            if (p->m_isDart) return 'W';
            if (p->m_isRobot) return 'R';
            if (p->m_isSpider) return 'P';
            if (p->m_isSwing) return 'G';
            return 'C';
        }

        char modeOf(sim::Player const& p) {
            if (p.isShip) return 'S';
            if (p.isBall) return 'B';
            if (p.isBird) return 'U';
            if (p.isDart) return 'W';
            if (p.isRobot) return 'R';
            if (p.isSpider) return 'P';
            if (p.isSwing) return 'G';
            return 'C';
        }

        char const* modeName(char mode) {
            switch (mode) {
            case 'S': return "ship";
            case 'B': return "ball";
            case 'U': return "UFO";
            case 'W': return "wave";
            case 'R': return "robot";
            case 'P': return "spider";
            case 'G': return "swing";
            default: return "cube";
            }
        }

        std::string fileSafe(std::string name) {
            for (char& c : name)
                if (!std::isalnum(static_cast<unsigned char>(c))) c = '_';
            return name.empty() ? "level" : name;
        }
    }

    struct PathCheck::Job {
        std::shared_ptr<sim::World> world;
        sim::Game start;
        std::vector<Sample> samples;
        std::vector<uint8_t> inputs;
        std::string level;
        int levelId = 0;
        std::string how;
        double tps = 240.0;
    };

    PathCheck& PathCheck::get() {
        static PathCheck instance;
        return instance;
    }

    void PathCheck::onReset(bool controlled) {
        if constexpr (!platform::kPathCheck) return;
        m_on = controlled;
        m_samples.clear();
        m_inputs.clear();
    }

    void PathCheck::onTick(PlayLayer* pl, int step) {
        if (!m_on || step < 0 || !pl->m_player1) return;
        // a tick played twice or skipped (editor, resync): this attempt can't be compared any more
        if (static_cast<size_t>(step) != m_samples.size() || m_samples.size() >= kMaxTicks) {
            m_on = step == 0 && m_samples.size() == 1;
            if (!m_on) return;
            m_samples.clear();
            m_inputs.clear();
        }
        auto body = [](PlayerObject* p) {
            auto const pos = p->getPosition();
            return Body{pos.x, pos.y, p->m_yVelocity, modeOf(p)};
        };
        Sample sample;
        sample.p1 = body(pl->m_player1);
        sample.dual = pl->m_gameState.m_isDualMode;
        if (sample.dual && pl->m_player2) sample.p2 = body(pl->m_player2);
        m_samples.push_back(sample);
    }

    void PathCheck::onInputs(int step, uint8_t buttons) {
        if (!m_on || step < 0) return;
        m_inputs.resize(static_cast<size_t>(step) + 1, buttons);
        m_inputs.back() = buttons;
    }

    void PathCheck::onLayerGone() {
        m_on = false;
        m_samples.clear();
        m_inputs.clear();
    }

    void PathCheck::finish(char const* how) {
        if (!m_on) return;
        m_on = false;
        auto* pl = PlayLayer::get();
        if (!pl || static_cast<int>(m_samples.size()) < kMinTicks || s_comparing.exchange(true)) return;
        auto job = std::make_shared<Job>();
        job->world = SimPlanner::get().copyStart(job->start);
        if (!job->world) {
            s_comparing = false;
            return;
        }
        job->samples = std::move(m_samples);
        job->inputs = std::move(m_inputs);
        m_samples.clear();
        m_inputs.clear();
        job->level = pl->m_level ? std::string(pl->m_level->m_levelName) : "level";
        job->levelId = pl->m_level ? static_cast<int>(pl->m_level->m_levelID.value()) : 0;
        job->how = how;
        job->tps = Settings::get().effectiveTps();
        sim::Thread([job] {
            platform::lowerThreadPriority();
            compare(*job);
            s_comparing = false;
        }).detach();
    }

    void PathCheck::compare(Job const& job) {
        sim::Game game = job.start;
        std::vector<Sample> simulated;
        simulated.reserve(job.samples.size());
        auto body = [](sim::Player const& p) { return Body{p.x, p.y, p.yVelocity, modeOf(p)}; };
        auto same = [](Body const& a, Body const& b) {
            return std::bit_cast<uint32_t>(a.x) == std::bit_cast<uint32_t>(b.x) &&
                   std::bit_cast<uint32_t>(a.y) == std::bit_cast<uint32_t>(b.y) &&
                   std::bit_cast<uint64_t>(a.yVelocity) == std::bit_cast<uint64_t>(b.yVelocity) && a.mode == b.mode;
        };
        auto left = [](Body const& a, Body const& b) {
            return std::fabs(a.x - b.x) > kLeft || std::fabs(a.y - b.y) > kLeft || a.mode != b.mode;
        };
        int firstDigit = -1;
        int firstLeft = -1;
        int simDied = -1;
        float worst = 0.f;
        for (size_t t = 0; t < job.samples.size(); ++t) {
            Sample const& real = job.samples[t];
            Sample sim;
            sim.p1 = body(game.p1);
            sim.dual = game.isDualMode;
            if (sim.dual) sim.p2 = body(game.p2);
            simulated.push_back(sim);
            bool const dualSame = sim.dual == real.dual;
            if (firstDigit < 0 && (!same(real.p1, sim.p1) || !dualSame || (real.dual && !same(real.p2, sim.p2)))) firstDigit = static_cast<int>(t);
            if (firstLeft < 0) {
                if (left(real.p1, sim.p1) || !dualSame || (real.dual && left(real.p2, sim.p2))) firstLeft = static_cast<int>(t);
                else worst = std::max({worst, std::fabs(real.p1.x - sim.p1.x), std::fabs(real.p1.y - sim.p1.y)});
            }
            if (game.died) {
                if (simDied < 0) simDied = game.tick;
                break;
            }
            if (game.completed || t >= job.inputs.size()) break;
            sim::stepTick(game, job.inputs[t]);
        }
        int const ticks = static_cast<int>(simulated.size());
        bool const realDied = job.how == "death";
        std::string verdict;
        if (firstLeft >= 0) {
            verdict = fmt::format("the game left the simulated path at tick {} ({:.2f} s, {})", firstLeft, firstLeft / job.tps,
                                  modeName(job.samples[static_cast<size_t>(firstLeft)].p1.mode));
        } else if (simDied >= 0 && !realDied) {
            verdict = fmt::format("the simulator dies at tick {}, the game did not", simDied);
        } else if (realDied && simDied < 0) {
            verdict = fmt::format("the game died at tick {}, the simulator did not", ticks - 1);
        } else if (firstDigit >= 0) {
            verdict = fmt::format("same path for {} ticks, tiny differences from tick {} (at most {:.6f})", ticks, firstDigit, worst);
        } else {
            verdict = fmt::format("exactly the same for all {} ticks", ticks);
        }
        bool const good = firstLeft < 0 && (simDied >= 0) == realDied;

        auto const dir = saveDir() / "path-check";
        std::error_code error;
        std::filesystem::create_directories(dir, error);
        char stamp[32];
        std::time_t const now = std::time(nullptr);
        std::strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", std::localtime(&now));
        auto const path = dir / fmt::format("{}_{}_{}.txt", fileSafe(job.level), job.levelId, stamp);
        std::ofstream file(path, std::ios::out | std::ios::trunc);
        if (file.is_open()) {
            file << "Laplace path check\nresult: " << verdict << "\n";
            file << fmt::format("mod {}, {}, game rules: {}\n", Mod::get()->getVersion().toVString(), GEODE_PLATFORM_NAME, sim::kGameBuildName);
            file << fmt::format("level \"{}\" ({}), {:g} TPS, ended by: {}, {} ticks played, {} compared\n", job.level, job.levelId, job.tps, job.how, job.samples.size(), ticks);
            file << fmt::format("first different digit: tick {}, first different path: tick {}, simulator died: tick {} (object {})\n", firstDigit, firstLeft, simDied, game.killerUid);
            file << fmt::format("start: x {:a} y {:a}, seed {:08x}\n", job.start.p1.x, job.start.p1.y, job.start.rngSeed);
            auto row = [](Body const& b) { return fmt::format("{} {:.9g} {:.9g} {:.17g}", b.mode, b.x, b.y, b.yVelocity); };
            auto window = [&](char const* title, int center) {
                if (center < 0) return;
                int const around = static_cast<int>(std::llround(kSecondsAround * job.tps));
                file << fmt::format("\n{}\ntick buttons | game: mode x y speed | simulator: mode x y speed\n", title);
                int const last = std::min(static_cast<int>(job.samples.size()), center + around);
                for (int t = std::max(0, center - around); t < last; ++t) {
                    auto const i = static_cast<size_t>(t);
                    Sample const& real = job.samples[i];
                    file << t << ' ' << (i < job.inputs.size() ? static_cast<int>(job.inputs[i]) : -1) << " | " << row(real.p1);
                    if (real.dual) file << " / " << row(real.p2);
                    if (i < simulated.size()) {
                        file << " | " << row(simulated[i].p1);
                        if (simulated[i].dual) file << " / " << row(simulated[i].p2);
                    }
                    file << (t == center ? "  <--\n" : "\n");
                }
            };
            int const end = firstLeft >= 0 ? firstLeft : good ? -1 : ticks - 1;
            window("Around the place where they part:", end);
            if (firstDigit >= 0 && (end < 0 || firstDigit < end - static_cast<int>(kSecondsAround * job.tps))) window("Around the first different digit:", firstDigit);
            file << "\nbuttons (tick:buttons at every change):";
            for (size_t t = 0; t < job.inputs.size(); ++t)
                if (t == 0 || job.inputs[t] != job.inputs[t - 1]) file << ' ' << t << ':' << static_cast<int>(job.inputs[t]);
            file << "\n";
        }
        Log::printf("path check of {} ({}): {} -> path-check/{}", job.level, job.levelId, verdict, pathText(path.filename()));
        if (!good) SimPlanner::get().exportLevel("path check");
        geode::queueInMainThread([verdict, good] {
            Notification::create("Path check: " + verdict, good ? NotificationIcon::Success : NotificationIcon::Warning, 6.f)->show();
        });
    }

}
