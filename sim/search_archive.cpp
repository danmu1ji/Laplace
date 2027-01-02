// The offline search as a whole: the beam search, and the archive search where the beam gives up or stays stuck. A prefix
// that got well past such a spot goes back to the beam, which is much faster on the normal parts of a level.

#include "search_internal.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <utility>

namespace ap::sim {
    namespace {
        constexpr long kStuckTicks = 5'000'000;      // no progress for so many simulated ticks: the archive gets a turn
        constexpr double kArchiveSeconds = 3.0;      // first turn of the archive while a stuck beam waits, each one without success doubles the next
        constexpr double kAloneSeconds = 120.0;      // without a time limit and after the beam gave up, the search ends after this
        constexpr double kPastSeconds = 2.0;         // level time past the spot before the beam gets the prefix
        constexpr double kPrefixBack = 1.0;          // level time cut from the end of that prefix, its last states may be doomed

        // a beam search from the end of a prefix, with all it refers to
        struct Beam {
            std::vector<uint8_t> prefix;
            Game from;
            SearchOptions opt;
            std::function<void(int, int)> const& progress;
            SearchRun run;

            Beam(Game const& start, std::vector<uint8_t> inputs, SearchOptions const& options, std::atomic<bool> const* cancel,
                 std::function<void(int, int)> const& onProgress)
                : prefix(std::move(inputs)), from(start), opt(options), progress(onProgress), run(from, opt, cancel, progress) {
                for (uint8_t b : prefix) {
                    stepTick(from, b);
                    opt.priorPath.push_back({from.p1.x, from.p1.y, static_cast<float>(from.tick)});
                }
                opt.priorInputs.insert(opt.priorInputs.end(), prefix.begin(), prefix.end());
                if (options.onPrefix && !prefix.empty())
                    opt.onPrefix = [this, &options](std::vector<uint8_t> const& tail) { options.onPrefix(withPrefix(tail)); };
                if (options.onRoute && !prefix.empty())
                    opt.onRoute = [this, &options](std::vector<uint8_t> const& tail, float x) { options.onRoute(withPrefix(tail), x); };
            }
            Beam(Beam const&) = delete;
            Beam& operator=(Beam const&) = delete;

            std::vector<uint8_t> withPrefix(std::vector<uint8_t> const& tail) const {
                std::vector<uint8_t> out = prefix;
                out.insert(out.end(), tail.begin(), tail.end());
                return out;
            }
        };

        void addStats(SearchStats& sum, SearchStats const& s) {
            sum.ticksSimulated += s.ticksSimulated;
            sum.maxLayer = std::max(sum.maxLayer, s.maxLayer);
            sum.threadsUsed = std::max(sum.threadsUsed, s.threadsUsed);
            sum.widenings += s.widenings;
            sum.softRestarts += s.softRestarts;
            sum.hardPops += s.hardPops;
            sum.expandSeconds += s.expandSeconds;
            sum.mergeSeconds += s.mergeSeconds;
            sum.awayKills += s.awayKills;
            sum.revisitKills += s.revisitKills;
            sum.stuckKills += s.stuckKills;
            sum.escapeKills += s.escapeKills;
            sum.debtRungs += s.debtRungs;
            sum.adaptTicks += s.adaptTicks;
            sum.adaptNarrow += s.adaptNarrow;
            sum.debtAccepted += s.debtAccepted;
            sum.debtTicks += s.debtTicks;
        }
    }

    bool search_impl::archiveAllowed(Game const& start, SearchOptions const& opt, std::atomic<bool> const* cancel) {
        return opt.archive && !opt.playedTicks && !opt.menuGoal && opt.horizonTicks <= 0 && opt.maxTicks <= 0 &&
               opt.stallSeconds <= 0 && (opt.timeLimit > 0 || opt.maxSteps > 0 || cancel) && start.world && !start.world->platformer;
    }

    SearchResult search_impl::searchWithArchive(Game const& start, SearchOptions const& opt, std::atomic<bool> const* cancel,
                                                std::function<void(int, int)> const& progress, SearchResult const* failed) {
        auto const t0 = std::chrono::steady_clock::now();
        auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
        auto cancelled = [&] { return cancel && cancel->load(); };
        double const tps = searchTps(start, opt);
        size_t const past = static_cast<size_t>(std::max(1L, std::lround(tps * kPastSeconds)));
        size_t const back = static_cast<size_t>(std::max(1L, std::lround(tps * kPrefixBack)));

        std::unique_ptr<Beam> beam;
        std::unique_ptr<ArchiveSearch> archive;
        SearchResult first;                // what the beam found from the start
        std::vector<uint8_t> route;        // furthest one
        SearchStats dropped;               // of the beams that are gone
        long archiveSteps = 0;
        std::vector<std::array<float, 3>> closed;  // teleports the beam does not take
        int runs = 0;
        int handOffs = 0;
        double archiveSeconds = 0;
        int threads = 1;
        double turn = kArchiveSeconds;

        // of opt.maxSteps; a beam that failed before this was paid for by the caller
        auto stepsLeft = [&] {
            long used = dropped.ticksSimulated + archiveSteps - (failed ? failed->stats.ticksSimulated : 0);
            if (beam) used += beam->run.simulated.load();
            return opt.maxSteps - used;
        };
        auto finish = [&](SearchResult r, bool success, std::string why) {
            r.success = success;
            r.why = std::move(why);
            r.startTick = start.tick;
            r.inputs = std::move(route);
            r.endTick = r.startTick + static_cast<int>(r.inputs.size());
            r.presses = countPresses(r.inputs, heldButtons(start));
            r.stats = dropped;
            r.stats.ticksSimulated += archiveSteps;
            r.stats.archiveRuns = runs;
            r.stats.archiveHandOffs = handOffs;
            r.stats.archiveSeconds = archiveSeconds;
            r.stats.seconds = elapsed() + (failed ? failed->stats.seconds : 0.0);
            beam.reset();
            archive.reset();
            polishResult(start, opt, threads, r, cancel, progress);
            return r;
        };
        auto dropBeam = [&] {
            if (beam) addStats(dropped, beam->run.res.stats);
            beam.reset();
        };
        auto startBeam = [&](std::vector<uint8_t> prefix) {
            SearchOptions o = opt;
            if (opt.timeLimit > 0) o.timeLimit = std::max(0.1, opt.timeLimit - elapsed());
            if (opt.maxSteps > 0) o.maxSteps = std::max(1L, stepsLeft());
            beam = std::make_unique<Beam>(start, std::move(prefix), o, cancel, progress);
        };

        if (failed) {
            first = *failed;
            route = failed->inputs;
            dropped = failed->stats;
            threads = std::max(1, failed->stats.threadsUsed);
        } else {
            startBeam({});
        }

        while (true) {
            if (beam) {
                beam->run.stuckTicks = kStuckTicks;
                SearchResult r = beam->run.run();
                threads = beam->run.nThreads;
                bool const paused = beam->run.paused;
                if (runs == 0 && !paused && (r.success || cancelled())) {
                    beam.reset();
                    polishResult(start, opt, threads, r, cancel, progress);
                    return r;
                }
                std::vector<uint8_t> found = beam->withPrefix(r.inputs);
                if (runs == 0) first = r;
                if (r.success) {
                    route = std::move(found);
                    dropBeam();
                    return finish(first, true, r.why);
                }
                if (debugOptions().check)
                    std::fprintf(stderr, "[archive] %.1f s : the beam stopped, %s ; %zu ticks, furthest %zu\n", elapsed(), r.why.c_str(), found.size(), route.size());
                if (archive) archive->addRoute(found);
                if (found.size() > route.size()) route = std::move(found);
                closed = beam->run.closedTeleports();
                if (!paused) dropBeam();
            }
            double const left = opt.timeLimit > 0 ? opt.timeLimit - elapsed() : 0.0;
            if (cancelled() || (opt.timeLimit > 0 && left <= 0.1) || (opt.maxSteps > 0 && stepsLeft() <= 0)) break;

            if (!archive) {
                ArchiveOptions o;
                o.tps = tps;
                o.threads = threads;
                o.memoryMb = opt.archiveMemoryMb;
                o.swift = opt.swift;
                o.maxCps = opt.maxCps;
                o.antiSecretWay = opt.antiSecretWay;
                o.payTolls = opt.payTolls;
                o.keepLane = opt.keepLane;
                o.soloPortals = false;  // the beam is already stuck
                o.maxRate = opt.maxRate;
                o.priorInputs = opt.priorInputs;
                o.threadInit = opt.threadInit;
                archive = std::make_unique<ArchiveSearch>(start, o);
                archive->addRoute(route);
            }
            archive->avoidTeleports(closed);
            // without a beam to go back to, the archive works until it passes the spot
            bool const alone = !beam;
            double const seconds = opt.timeLimit > 0 ? (alone ? left : std::min(turn, left)) : opt.maxSteps > 0 ? 0.0 : alone ? kAloneSeconds : turn;
            long maxSteps = 0;
            if (opt.maxSteps > 0) maxSteps = alone ? stepsLeft() : static_cast<long>(std::min(turn * kStepsPerSecond, static_cast<double>(stepsLeft())));
            size_t const goal = route.size() + past;
            double const runStart = elapsed();
            ArchiveResult a = archive->run(
                    seconds, cancel, [&](ArchiveResult const& r) {
                        if (progress) progress(r.tick, 0);
                        if (opt.onRoute && r.inputs.size() > route.size()) opt.onRoute(r.inputs, r.x);
                    },
                    start.tick + static_cast<int>(goal), maxSteps);
            ++runs;
            archiveSeconds += elapsed() - runStart;
            archiveSteps = static_cast<long>(a.steps);
            if (a.inputs.size() > route.size() || a.completed) route = std::move(a.inputs);
            if (debugOptions().check)
                std::fprintf(stderr, "[archive] %.1f s : archive run %d of %.1f s, furthest %zu (x %.0f)%s\n", elapsed(), runs, elapsed() - runStart, route.size(), a.x, a.completed ? ", level complete" : "");
            if (a.completed) {
                dropBeam();
                return finish(first, true, "level complete, archive search");
            }
            if (route.size() >= goal) {
                dropBeam();
                startBeam({route.begin(), route.end() - static_cast<long>(back)});
                ++handOffs;
                turn = kArchiveSeconds;
            } else {
                if (alone && opt.timeLimit <= 0) break;
                turn *= 2;
            }
        }
        dropBeam();
        std::string why = cancelled() ? "cancelled" : "time budget used up (tick " + std::to_string(start.tick + static_cast<int>(route.size())) + ")";
        if (!cancelled() && first.why.rfind("no path", 0) == 0) why = first.why + ", the archive search stopped at tick " + std::to_string(start.tick + static_cast<int>(route.size()));
        return finish(first, false, std::move(why));
    }

}
