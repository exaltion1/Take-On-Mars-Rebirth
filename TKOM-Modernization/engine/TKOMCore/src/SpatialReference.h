#pragma once

// Offline reference model of the observed retail insertion and removal paths.
#include <cstddef>
#include <limits>
#include <vector>

namespace tkom::spatial {

struct Bounds {
    float min[3];
    float max[3];
};

class ReferenceTree {
public:
    using Index = std::size_t;
    static constexpr Index none = std::numeric_limits<Index>::max();

    // Reserve contiguous storage before an insertion batch.
    void reserveLeaves(std::size_t count);
    // start must be an active node, or none to start at the root.
    Index insert(const Bounds& bounds, Index start = none);
    // A nonnegative lookahead climbs from the removal anchor before reinserting.
    // The default starts at the root. Erased indices may be reused.
    void update(Index leaf, const Bounds& bounds, int lookahead = -1);
    void erase(Index leaf);

    struct Node {
        Bounds bounds{};
        Index parent = none;
        Index child[2] = {none, none};
    };

    Index root() const { return root_; }
    const Node& node(Index index) const { return nodes_.at(index); }

private:
    Index allocate(const Bounds& bounds);
    void attach(Index leaf, Index start);
    Index detach(Index leaf);
    Index refit(Index parent, bool shrinking);
    std::vector<Node> nodes_;
    std::vector<Index> free_leaves_;
    Index root_ = none;
    Index cached_parent_ = none;
};

}
