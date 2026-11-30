#include "PageOrganizePlan.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace {

uint64_t sourcePairKey(int sourceId, int sourceIndex) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(sourceId)) << 32) |
           static_cast<uint32_t>(sourceIndex);
}

} // namespace

namespace ui {

PageOrganizePlan::PageOrganizePlan(int sourcePageCount)
    : m_sourcePageCount(std::max(0, sourcePageCount)) {
    reset();
}

void PageOrganizePlan::reset() {
    m_secondarySources.clear();
    m_entries.clear();
    m_entries.reserve(static_cast<size_t>(m_sourcePageCount));
    for (int i = 0; i < m_sourcePageCount; ++i) {
        m_entries.push_back(pdf::PageSpec{i, 0, 0});
    }
}

bool PageOrganizePlan::isUnchanged() const noexcept {
    if (m_entries.size() != static_cast<size_t>(m_sourcePageCount)) {
        return false;
    }
    for (int i = 0; i < m_sourcePageCount; ++i) {
        const auto& e = m_entries[static_cast<size_t>(i)];
        if (e.sourceId != 0 || e.sourceIndex != i || e.rotationDegrees != 0) {
            return false;
        }
    }
    return true;
}

bool PageOrganizePlan::containsSourcePage(int sourceIndex) const noexcept {
    for (const auto& e : m_entries) {
        if (e.sourceId == 0 && e.sourceIndex == sourceIndex) {
            return true;
        }
    }
    return false;
}

int PageOrganizePlan::addSecondarySource(std::string path, std::string canonicalPath,
                                         std::string displayName, int pageCount) {
    if (path.empty() || canonicalPath.empty() || displayName.empty() || pageCount <= 0 ||
        m_secondarySources.size() >= pdf::kMaxSecondarySources) {
        return 0;
    }
    const auto duplicate = std::find_if(m_secondarySources.begin(), m_secondarySources.end(),
                                        [&canonicalPath](const SecondarySource& source) {
                                            return source.canonicalPath == canonicalPath;
                                        });
    if (duplicate != m_secondarySources.end()) {
        return 0;
    }
    m_secondarySources.push_back({std::move(path), std::move(canonicalPath),
                                  std::move(displayName), pageCount});
    return static_cast<int>(m_secondarySources.size());
}

bool PageOrganizePlan::insertPages(int position, int sourceId, const std::vector<int>& sourceIndices) {
    if (position < 0 || position > count() || sourceIndices.empty() ||
        sourceIndices.size() > pdf::kMaxOrganizedPages - std::min(m_entries.size(), pdf::kMaxOrganizedPages)) {
        return false;
    }

    int sourcePageCount = m_sourcePageCount;
    if (sourceId > 0 && sourceId <= static_cast<int>(m_secondarySources.size())) {
        sourcePageCount = m_secondarySources[static_cast<size_t>(sourceId - 1)].pageCount;
    } else if (sourceId != 0) {
        return false;
    }

    std::unordered_set<uint64_t> seen;
    seen.reserve(m_entries.size() + sourceIndices.size());
    for (const auto& entry : m_entries) {
        seen.insert(sourcePairKey(entry.sourceId, entry.sourceIndex));
    }

    std::vector<pdf::PageSpec> inserted;
    inserted.reserve(sourceIndices.size());
    for (int sourceIndex : sourceIndices) {
        if (sourceIndex < 0 || sourceIndex >= sourcePageCount ||
            !seen.insert(sourcePairKey(sourceId, sourceIndex)).second) {
            return false;
        }
        inserted.push_back(pdf::PageSpec{sourceIndex, 0, sourceId});
    }

    m_entries.insert(m_entries.begin() + position, inserted.begin(), inserted.end());
    return true;
}

bool PageOrganizePlan::deleteAt(int pos) {
    if (pos < 0 || pos >= count() || count() <= 1) {
        return false;
    }
    m_entries.erase(m_entries.begin() + pos);
    removeUnusedSources();
    return true;
}

bool PageOrganizePlan::deletePositions(const std::vector<int>& positions) {
    if (positions.empty()) {
        return false;
    }
    std::vector<bool> toRemove(m_entries.size(), false);
    int removeCount = 0;
    for (int pos : positions) {
        if (pos >= 0 && pos < count() && !toRemove[static_cast<size_t>(pos)]) {
            toRemove[static_cast<size_t>(pos)] = true;
            ++removeCount;
        }
    }
    if (removeCount == 0 || removeCount >= count()) {
        return false;
    }
    std::vector<pdf::PageSpec> kept;
    kept.reserve(m_entries.size() - static_cast<size_t>(removeCount));
    for (size_t i = 0; i < m_entries.size(); ++i) {
        if (!toRemove[i]) {
            kept.push_back(m_entries[i]);
        }
    }
    m_entries = std::move(kept);
    removeUnusedSources();
    return true;
}

bool PageOrganizePlan::restore(int sourceIndex) {
    if (sourceIndex < 0 || sourceIndex >= m_sourcePageCount || containsSourcePage(sourceIndex) ||
        m_entries.size() >= pdf::kMaxOrganizedPages) {
        return false;
    }
    auto it = std::find_if(m_entries.begin(), m_entries.end(), [sourceIndex](const pdf::PageSpec& e) {
        return e.sourceId == 0 && e.sourceIndex > sourceIndex;
    });
    if (it == m_entries.end()) {
        const auto lastPrimary = std::find_if(m_entries.rbegin(), m_entries.rend(), [](const pdf::PageSpec& e) {
            return e.sourceId == 0;
        });
        it = lastPrimary == m_entries.rend()
            ? m_entries.begin()
            : std::next(lastPrimary).base();
    }
    m_entries.insert(it, pdf::PageSpec{sourceIndex, 0, 0});
    return true;
}

bool PageOrganizePlan::move(int fromPos, int toPos) {
    const int n = count();
    if (fromPos < 0 || fromPos >= n || toPos < 0 || toPos >= n) {
        return false;
    }
    if (fromPos == toPos) {
        return true;
    }
    const pdf::PageSpec item = m_entries[static_cast<size_t>(fromPos)];
    m_entries.erase(m_entries.begin() + fromPos);
    m_entries.insert(m_entries.begin() + toPos, item);
    return true;
}

bool PageOrganizePlan::reorderBySourceIndices(const std::vector<int>& newSourceOrder) {
    if (newSourceOrder.size() != m_entries.size()) {
        return false;
    }
    if (std::any_of(m_entries.begin(), m_entries.end(), [](const pdf::PageSpec& entry) {
            return entry.sourceId != 0;
        })) {
        return false;
    }
    std::unordered_map<int, pdf::PageSpec> bySource;
    bySource.reserve(m_entries.size());
    for (const auto& e : m_entries) {
        bySource.emplace(e.sourceIndex, e);
    }

    std::unordered_set<int> seen;
    seen.reserve(newSourceOrder.size());
    std::vector<pdf::PageSpec> reordered;
    reordered.reserve(newSourceOrder.size());

    for (int srcIdx : newSourceOrder) {
        auto it = bySource.find(srcIdx);
        if (it == bySource.end() || !seen.insert(srcIdx).second) {
            return false;
        }
        reordered.push_back(it->second);
    }
    m_entries = std::move(reordered);
    return true;
}

bool PageOrganizePlan::reorderBySourcePairs(const std::vector<std::pair<int, int>>& newSourceOrder) {
    if (newSourceOrder.size() != m_entries.size()) {
        return false;
    }
    std::unordered_map<uint64_t, pdf::PageSpec> bySourcePair;
    bySourcePair.reserve(m_entries.size());
    for (const auto& entry : m_entries) {
        bySourcePair.emplace(sourcePairKey(entry.sourceId, entry.sourceIndex), entry);
    }

    std::unordered_set<uint64_t> seen;
    seen.reserve(newSourceOrder.size());
    std::vector<pdf::PageSpec> reordered;
    reordered.reserve(newSourceOrder.size());
    for (const auto& [sourceId, sourceIndex] : newSourceOrder) {
        const uint64_t key = sourcePairKey(sourceId, sourceIndex);
        auto it = bySourcePair.find(key);
        if (sourceId < 0 || sourceIndex < 0 || it == bySourcePair.end() || !seen.insert(key).second) {
            return false;
        }
        reordered.push_back(it->second);
    }
    m_entries = std::move(reordered);
    return true;
}

void PageOrganizePlan::discardUnusedSecondarySources() {
    removeUnusedSources();
}

bool PageOrganizePlan::rotateBy(int pos, int deltaDegrees) {
    if (pos < 0 || pos >= count()) {
        return false;
    }
    int& rot = m_entries[static_cast<size_t>(pos)].rotationDegrees;
    rot = ((rot + deltaDegrees) % 360 + 360) % 360;
    return true;
}

bool PageOrganizePlan::rotateClockwise(int pos) {
    return rotateBy(pos, 90);
}

bool PageOrganizePlan::rotateCounterClockwise(int pos) {
    return rotateBy(pos, -90);
}

void PageOrganizePlan::removeUnusedSources() {
    if (m_secondarySources.empty()) {
        return;
    }
    std::vector<bool> used(m_secondarySources.size() + 1, false);
    for (const auto& entry : m_entries) {
        if (entry.sourceId > 0 && entry.sourceId < static_cast<int>(used.size())) {
            used[static_cast<size_t>(entry.sourceId)] = true;
        }
    }

    std::vector<int> remap(m_secondarySources.size() + 1, 0);
    std::vector<SecondarySource> retained;
    retained.reserve(m_secondarySources.size());
    for (size_t i = 0; i < m_secondarySources.size(); ++i) {
        if (used[i + 1]) {
            retained.push_back(std::move(m_secondarySources[i]));
            remap[i + 1] = static_cast<int>(retained.size());
        }
    }
    for (auto& entry : m_entries) {
        if (entry.sourceId > 0 && entry.sourceId < static_cast<int>(remap.size())) {
            entry.sourceId = remap[static_cast<size_t>(entry.sourceId)];
        }
    }
    m_secondarySources = std::move(retained);
}

} // namespace ui
