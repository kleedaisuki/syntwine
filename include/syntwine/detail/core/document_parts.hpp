#pragma once

#include "syntwine/detail/core/core.hpp"

#include <algorithm>
#include <cassert>
#include <span>
#include <utility>

namespace syntwine {

class DocumentParts {
    using Leaf = std::vector<NodePtr>;
    struct Chunk;
    using Tree = std::shared_ptr<const Chunk>;

    struct Branch {
        Tree left, right;
    };

    struct Chunk {
        std::size_t size;
        unsigned height;
        std::variant<Leaf, Branch> data;
    };

    static constexpr std::size_t chunk_size = 32;

public:
    DocumentParts() = default;

    DocumentParts(const DocumentParts& other)
        : root_(other.root_),
          head_(copy(other.head_)),
          tail_(copy(other.tail_)) {}

    DocumentParts(DocumentParts&&) noexcept = default;

    std::size_t
    size() const noexcept {
        return head_.size() + (root_ ? root_->size : 0) + tail_.size();
    }

    void
    push(NodePtr node) {
        tail_.push_back(std::move(node));
        if (tail_.size() == chunk_size)
            root_ = join(root_, leaf(std::exchange(tail_, {})));
    }

    void
    push_front(NodePtr node) {
        head_.insert(head_.begin(), std::move(node));
        if (head_.size() == chunk_size)
            root_ = join(leaf(std::exchange(head_, {})), root_);
    }

    template <class Populate>
    void
    extend(Populate populate, bool front) {
        // Consume once in declaration order. Pack full leaves in one linear build.
        std::vector<Tree> blocks;
        Leaf prefix;
        auto& pending = front ? prefix : tail_;
        populate([&](NodePtr part) {
            if (pending.empty())
                pending.reserve(chunk_size);
            pending.push_back(std::move(part));
            if (pending.size() == chunk_size)
                blocks.push_back(leaf(std::exchange(pending, {})));
        });
        for (auto item = prefix.rbegin(); item != prefix.rend(); ++item)
            push_front(std::move(*item));
        if (blocks.empty())
            return;
        auto batch = pack(blocks);
        root_ = front ? join(batch, seal()) : join(root_, batch);
    }

    void
    insert(std::size_t index, NodePtr node) {
        if (index == size())
            return push(std::move(node));
        if (index == 0)
            return push_front(std::move(node));
        root_ = edit(seal(), index, true, std::move(node));
    }

    void
    replace(std::size_t index, NodePtr node) {
        root_ = edit(seal(), index, false, std::move(node));
    }

    void
    erase(std::size_t index) {
        root_ = edit(seal(), index, false, {});
    }

    void
    slice(std::size_t start, std::size_t length) {
        root_ = range(seal(), start, start + length);
    }

    template <class Fn>
    void
    visit(Fn&& fn) const {
        for (const auto& node : head_)
            fn(node);
        if (root_)
            visit_chunk(*root_, fn);
        for (const auto& node : tail_)
            fn(node);
    }

    void
    append_to(std::vector<NodePtr>& nodes) const {
        nodes.reserve(nodes.size() + size());
        visit([&](const NodePtr& node) { nodes.push_back(node); });
    }

private:
    // Only the two partial leaves belong to the builder. Published chunks are immutable.
    Tree root_;
    Leaf head_, tail_;

    static Leaf
    copy(const Leaf& nodes) {
        Leaf result;
        if (!nodes.empty()) {
            result.reserve(chunk_size);
            result.assign(nodes.begin(), nodes.end());
        }
        return result;
    }

    static Tree
    leaf(Leaf nodes) {
        if (nodes.empty())
            return {};
        return std::make_shared<const Chunk>(Chunk{nodes.size(), 0, std::move(nodes)});
    }

    Tree
    seal() {
        auto left = leaf(std::exchange(head_, {}));
        auto right = leaf(std::exchange(tail_, {}));
        return join(join(left, root_), right);
    }

    static Tree
    branch(const Tree& left, const Tree& right) {
        assert(left->height <= right->height + 1 && right->height <= left->height + 1);
        return std::make_shared<const Chunk>(Chunk{
            left->size + right->size,
            1 + std::max(left->height, right->height),
            Branch{left, right}
        });
    }

    static Tree
    pack(std::span<const Tree> blocks) {
        if (blocks.size() == 1)
            return blocks.front();
        const auto half = blocks.size() / 2;
        return branch(pack(blocks.first(half)), pack(blocks.subspan(half)));
    }

    // Conc-tree join descends the taller spine and keeps child heights within one.
    static Tree
    join(const Tree& left, const Tree& right) {
        if (!left)
            return right;
        if (!right)
            return left;
        if (left->height > right->height + 1) {
            const auto& [a, b] = std::get<Branch>(left->data);
            if (a->height >= b->height)
                return branch(a, join(b, right));
            const auto& [c, d] = std::get<Branch>(b->data);
            auto end = join(d, right);
            return end->height < a->height ? branch(a, branch(c, end)) : branch(branch(a, c), end);
        }
        if (right->height > left->height + 1) {
            const auto& [a, b] = std::get<Branch>(right->data);
            if (b->height >= a->height)
                return branch(join(left, a), b);
            const auto& [c, d] = std::get<Branch>(a->data);
            auto start = join(left, c);
            return start->height < b->height ? branch(branch(start, d), b)
                                             : branch(start, branch(d, b));
        }
        return branch(left, right);
    }

    static Tree
    edit(const Tree& tree, std::size_t index, bool insert, NodePtr node) {
        if (const auto* pair = std::get_if<Branch>(&tree->data)) {
            const auto& [left, right] = *pair;
            if (index < left->size)
                return join(edit(left, index, insert, std::move(node)), right);
            return join(left, edit(right, index - left->size, insert, std::move(node)));
        }
        auto nodes = std::get<Leaf>(tree->data);
        if (insert)
            nodes.insert(nodes.begin() + index, std::move(node));
        else if (node)
            nodes[index] = std::move(node);
        else
            nodes.erase(nodes.begin() + index);
        if (nodes.size() <= chunk_size)
            return leaf(std::move(nodes));
        auto mid = nodes.begin() + chunk_size / 2;
        return branch(leaf({nodes.begin(), mid}), leaf({mid, nodes.end()}));
    }

    static Tree
    range(const Tree& tree, std::size_t first, std::size_t last) {
        if (first == last)
            return {};
        if (first == 0 && last == tree->size)
            return tree;
        if (const auto* nodes = std::get_if<Leaf>(&tree->data))
            return leaf({nodes->begin() + first, nodes->begin() + last});
        const auto& [left, right] = std::get<Branch>(tree->data);
        auto pivot = left->size;
        if (last <= pivot)
            return range(left, first, last);
        if (first >= pivot)
            return range(right, first - pivot, last - pivot);
        return join(range(left, first, pivot), range(right, 0, last - pivot));
    }

    template <class Fn>
    static void
    visit_chunk(const Chunk& chunk, Fn& fn) {
        if (const auto* split = std::get_if<Branch>(&chunk.data)) {
            visit_chunk(*split->left, fn);
            visit_chunk(*split->right, fn);
        } else {
            for (const auto& node : std::get<Leaf>(chunk.data))
                fn(node);
        }
    }
};

} // namespace syntwine
