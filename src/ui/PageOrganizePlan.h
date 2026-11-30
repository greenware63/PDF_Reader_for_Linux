#pragma once

#include <cstddef>
#include "engine/PageOrganizationTypes.h"
#include <string>
#include <utility>
#include <vector>

namespace ui {

/**
 * @brief Pure, GUI-free model holding page order, deletions, and rotation deltas
 * for the Organize Pages dialog.
 *
 * Invariants:
 *  - Every entry's sourceIndex is valid for its source.
 *  - No duplicate (sourceId, sourceIndex) pairs.
 *  - The plan is never empty after a successful operation.
 *  - Every rotationDegrees is normalized to {0, 90, 180, 270}.
 */
class PageOrganizePlan {
public:
    struct SecondarySource {
        std::string path;
        std::string canonicalPath;
        std::string displayName;
        int pageCount{0};
    };

    explicit PageOrganizePlan(int sourcePageCount = 0);

    int sourcePageCount() const noexcept { return m_sourcePageCount; }
    int count() const noexcept { return static_cast<int>(m_entries.size()); }
    bool empty() const noexcept { return m_entries.empty(); }
    bool isUnchanged() const noexcept;

    const std::vector<pdf::PageSpec>& pageSpecs() const noexcept { return m_entries; }
    const std::vector<SecondarySource>& secondarySources() const noexcept { return m_secondarySources; }
    bool containsSourcePage(int sourceIndex) const noexcept;

    /// Adds a probed secondary source and returns its one-based ID, or zero when rejected.
    int addSecondarySource(std::string path, std::string canonicalPath,
                           std::string displayName, int pageCount);

    /// Inserts selected page indices from a source at @p position, rejecting duplicate pairs and overflow.
    bool insertPages(int position, int sourceId, const std::vector<int>& sourceIndices);

    /// Deletes the entry at @p pos. Returns false if @p pos is out of range or would leave the plan empty.
    bool deleteAt(int pos);

    /// Deletes multiple entries by their current positions. Returns false if all entries would be deleted.
    bool deletePositions(const std::vector<int>& positions);

    /// Restores a deleted @p sourceIndex (with 0° rotation) in its natural source order.
    bool restore(int sourceIndex);

    /// Moves entry at @p fromPos to @p toPos.
    bool move(int fromPos, int toPos);

    /// Reorders entries to match @p newSourceOrder (must be a permutation of current entries' sourceIndex values).
    bool reorderBySourceIndices(const std::vector<int>& newSourceOrder);

    /// Reorders entries to match @p newSourceOrder (must be a permutation of current (sourceId, sourceIndex) pairs).
    bool reorderBySourcePairs(const std::vector<std::pair<int, int>>& newSourceOrder);

    /// Drops source metadata that has no remaining imported page, compacting source IDs.
    void discardUnusedSecondarySources();

    /// Rotates entry at @p pos by +90° (clockwise).
    bool rotateClockwise(int pos);

    /// Rotates entry at @p pos by -90° (+270° mod 360, counter-clockwise).
    bool rotateCounterClockwise(int pos);

    /// Resets the plan to the original unedited page order and 0° rotations.
    void reset();

private:
    bool rotateBy(int pos, int deltaDegrees);
    void removeUnusedSources();

    int m_sourcePageCount{0};
    std::vector<pdf::PageSpec> m_entries;
    std::vector<SecondarySource> m_secondarySources;
};

} // namespace ui
