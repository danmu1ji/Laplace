// TEMPORARY STUB, to be replaced by the real archive search (branch feat/archive-search): it only keeps the longest
// route it was given and searches nothing, so that the long search builds and runs with the beam alone.

#include "archive.hpp"

namespace ap::sim {

    struct ArchiveSearch::Impl {
        Game start;
        ArchiveResult best;
    };

    ArchiveSearch::ArchiveSearch(Game const& start, ArchiveOptions const&) : m_impl(new Impl{start, {}}) {}
    ArchiveSearch::~ArchiveSearch() = default;

    void ArchiveSearch::addRoute(std::vector<uint8_t> const& inputs) {
        if (inputs.size() > m_impl->best.inputs.size()) m_impl->best.inputs = inputs;
    }

    ArchiveResult ArchiveSearch::run(double, std::atomic<bool> const*, std::function<void(ArchiveResult const&)> const&) {
        return m_impl->best;
    }

    std::vector<std::vector<uint8_t>> ArchiveSearch::routes(size_t) const { return {}; }

}
