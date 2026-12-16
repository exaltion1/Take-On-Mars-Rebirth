#include "SpatialReference.h"

#include <cmath>
#include <stdexcept>

namespace tkom::spatial {
namespace {

Bounds merge(const Bounds& a, const Bounds& b) {
    Bounds merged{};
    for (int i = 0; i < 3; ++i) {
        merged.min[i] = a.min[i] < b.min[i] ? a.min[i] : b.min[i];
        merged.max[i] = a.max[i] > b.max[i] ? a.max[i] : b.max[i];
    }
    return merged;
}

float proximity(const Bounds& a, const Bounds& b) {
    float delta[3];
    for (int i = 0; i < 3; ++i)
        delta[i] = std::fabs((a.min[i] + a.max[i]) - (b.min[i] + b.max[i]));
    return (delta[0] + delta[2]) + delta[1];
}

bool contains(const Bounds& outer, const Bounds& inner) {
    for (int i = 0; i < 3; ++i)
        if (!(outer.min[i] <= inner.min[i] && outer.max[i] >= inner.max[i]))
            return false;
    return true;
}

bool equal(const Bounds& a, const Bounds& b) {
    for (int i = 0; i < 3; ++i)
        if (a.min[i] != b.min[i] || a.max[i] != b.max[i])
            return false;
    return true;
}

}

void ReferenceTree::reserveLeaves(std::size_t count) {
    if (count > nodes_.max_size() / 2)
        throw std::length_error("Spatial leaf capacity");
    nodes_.reserve(count * 2);
    free_leaves_.reserve(count);
}

ReferenceTree::Index ReferenceTree::allocate(const Bounds& bounds) {
    if (free_leaves_.empty()) {
        nodes_.push_back(Node{bounds});
        return nodes_.size() - 1;
    }
    const Index index = free_leaves_.back();
    free_leaves_.pop_back();
    nodes_[index] = Node{bounds};
    return index;
}

ReferenceTree::Index ReferenceTree::insert(const Bounds& bounds, Index start) {
    if (start != none && (start >= nodes_.size() ||
        (start != root_ && nodes_[start].parent == none)))
        throw std::invalid_argument("Expected an active starting node");
    const std::size_t needed = root_ != none && cached_parent_ == none ? 2 : 1;
    if (nodes_.capacity() - nodes_.size() < needed && free_leaves_.size() < needed)
        nodes_.reserve(nodes_.size() + (nodes_.size() / 2) + needed);
    const Index leaf = allocate(bounds);
    attach(leaf, start);
    return leaf;
}

void ReferenceTree::attach(Index leaf, Index start) {
    if (root_ == none) {
        root_ = leaf;
        return;
    }
    Index sibling = start == none ? root_ : start;
    while (nodes_[sibling].child[1] != none) {
        const auto& branch = nodes_[sibling].child;
        const Bounds& incoming = nodes_[leaf].bounds;
        sibling = branch[proximity(nodes_[branch[1]].bounds, incoming) <=
                         proximity(nodes_[branch[0]].bounds, incoming)];
    }
    const Index grandparent = nodes_[sibling].parent;
    const Bounds combined = merge(nodes_[leaf].bounds, nodes_[sibling].bounds);
    Index parent = cached_parent_;
    if (parent == none)
        parent = allocate(combined);
    else {
        cached_parent_ = none;
        nodes_[parent] = Node{combined};
    }
    nodes_[parent].parent = grandparent;
    nodes_[parent].child[0] = sibling;
    nodes_[parent].child[1] = leaf;
    nodes_[sibling].parent = parent;
    nodes_[leaf].parent = parent;
    if (grandparent == none)
        root_ = parent;
    else {
        auto& branch = nodes_[grandparent].child;
        branch[branch[1] == sibling] = parent;
        refit(grandparent, false);
    }
}

ReferenceTree::Index ReferenceTree::refit(Index parent, bool shrinking) {
    while (parent != none) {
        auto& entry = nodes_[parent];
        const Bounds& left = nodes_[entry.child[0]].bounds;
        const Bounds& right = nodes_[entry.child[1]].bounds;
        if (!shrinking && contains(entry.bounds, right) && contains(entry.bounds, left))
            return parent;
        const Bounds previous = entry.bounds;
        entry.bounds = merge(left, right);
        if (shrinking && equal(previous, entry.bounds))
            return parent;
        parent = entry.parent;
    }
    return root_;
}

ReferenceTree::Index ReferenceTree::detach(Index leaf) {
    if (leaf >= nodes_.size() || (leaf != root_ && nodes_[leaf].parent == none) ||
        nodes_[leaf].child[1] != none)
        throw std::invalid_argument("Expected a live leaf");
    if (leaf == root_) {
        root_ = none;
        return none;
    }
    const Index parent = nodes_[leaf].parent;
    const Index grandparent = nodes_[parent].parent;
    const Index sibling = nodes_[parent].child[nodes_[parent].child[0] == leaf];
    if (cached_parent_ != none) {
        free_leaves_.push_back(cached_parent_);
        nodes_[cached_parent_] = Node{};
    }
    cached_parent_ = parent;
    nodes_[parent] = Node{};
    nodes_[sibling].parent = grandparent;
    nodes_[leaf].parent = none;
    if (grandparent == none)
        root_ = sibling;
    else {
        auto& branch = nodes_[grandparent].child;
        branch[branch[1] == parent] = sibling;
        return refit(grandparent, true);
    }
    return root_;
}

void ReferenceTree::update(Index leaf, const Bounds& bounds, int lookahead) {
    Index start = detach(leaf);
    if (lookahead < 0)
        start = root_;
    else
        while (lookahead-- > 0 && start != none && nodes_[start].parent != none)
            start = nodes_[start].parent;
    nodes_[leaf].bounds = bounds;
    attach(leaf, start);
}

void ReferenceTree::erase(Index leaf) {
    if (free_leaves_.capacity() - free_leaves_.size() < 2)
        free_leaves_.reserve(free_leaves_.size() + free_leaves_.size() / 2 + 2);
    detach(leaf);
    free_leaves_.push_back(leaf);
}

}
