#pragma once

#include "syntwine/detail/core/budget.hpp"
#include "syntwine/detail/core/document_parts.hpp"
#include "syntwine/detail/core/drain.hpp"

#include <utility>

namespace syntwine::document {

enum class Format { raw, text, md, xml, json, toml };

struct PartStep {
    py::object fn;
    bool filter;
};

struct Post {
    std::string name;
    std::vector<NodePtr> dependencies;
    std::function<Bytes(Session&, const Bytes&)> compute;
    bool pure = true;
    enum class Action { compute, strip, wrap, prefix, suffix };
    Action action = Action::compute;
};

// An operation has one predecessor, but any number of later document versions
// can share it. Linearize the selected stream once, never once per new version.
template <class T>
class Stream {
    struct Link {
        T step;
        std::shared_ptr<const Link> previous;
        std::size_t length;
        mutable const Link* next_free = nullptr;
    };

public:
    void
    push(T step) {
        const auto size = length() + 1;
        last_.reset(new Link{std::move(step), std::move(last_), size}, Drain{});
    }

    std::size_t
    length() const noexcept {
        return last_ ? last_->length : 0;
    }

    std::vector<const T*>
    ordered() const {
        std::vector<const T*> result(length());
        for (auto* p = last_.get(); p; p = p->previous.get())
            result[p->length - 1] = &p->step;
        return result;
    }

private:
    std::shared_ptr<const Link> last_;
};

struct Layout final : NodeMetadata {
    explicit Layout(Format format)
        : format(format) {}

    Format format;
    NodePtr separator;
    std::shared_ptr<const DocumentParts> parts = std::make_shared<const DocumentParts>();
    Stream<PartStep> part_steps;
    Stream<Post> posts;
    std::optional<Budget> budget;
    bool pure = true;

    void
    append_declared_dependencies(std::vector<NodePtr>& nodes) const override {
        if (separator)
            nodes.push_back(separator);
        for (auto* post : posts.ordered())
            nodes.insert(nodes.end(), post->dependencies.begin(), post->dependencies.end());
        parts->append_to(nodes);
    }
};

} // namespace syntwine::document
