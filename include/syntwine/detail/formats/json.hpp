#pragma once

#include "syntwine/detail/core/core.hpp"

#include <jsoncons/json.hpp>

#include <bit>
#include <iterator>

struct yyjson_val;

namespace syntwine {

// Index a fixed field set by borrowing keys from the owning tree, tape or decoder.
template <class Field>
std::string_view
json_member_name(const Field& field) {
    if constexpr (requires { field.key(); })
        return field.key();
    else
        return field.name;
}

template <class Field, auto name = json_member_name<Field>>
class JsonIndex {
public:
    explicit JsonIndex(std::size_t count)
        : slots_(std::bit_ceil(2 * count)) {}

    Field*&
    operator[](std::string_view key) {
        const auto mask = slots_.size() - 1;
        const auto hash = std::hash<std::string_view>{}(key);
        auto i = hash & mask;
        while (slots_[i] && name(*slots_[i]) != key)
            i = (i + 1) & mask;
        return slots_[i];
    }

private:
    std::vector<Field*> slots_;
};

struct JsonPolicy : jsoncons::ordered_policy {
    template <class Target, class Value>
    static void
    append_unique(Target& target, std::string_view key, Value value) {
        std::pair item{key, std::move(value)};
        auto first = std::make_move_iterator(&item);
        target.insert(jsoncons::sorted_unique_range_tag{}, first, first + 1);
    }

    template <class Key, class Json>
    struct object : jsoncons::ordered_json_object<Key, Json> {
        using Base = jsoncons::ordered_json_object<Key, Json>;
        using Field = jsoncons::index_key_value<Json>;
        using Base::Base;

        void
        uninitialized_init(Field* fields, std::size_t count) {
            // jsoncons 1.10 scans the entire prefix for each key above its Bloom-filter limit.
            if (count <= Base::bloom_bytes)
                return Base::uninitialized_init(fields, count);
            this->reserve(count);
            // The decoder owns the names until this function returns. Move only the values.
            JsonIndex<const Field> index(count);
            for (std::size_t i = 0; i < count; ++i) {
                auto& field = fields[i];
                auto& slot = index[field.name];
                if (slot)
                    continue;
                slot = &field;
                append_unique(*this, field.name, std::move(field.value));
            }
        }
    };
};

using JsonTree = jsoncons::basic_json<char, JsonPolicy>;

class JsonTape {
public:
    static std::optional<JsonTape> read(const Bytes& source);
    std::optional<std::size_t> rows() const;
    JsonTape row(std::size_t index) const;
    JsonTree decode() const;
    py::object to_python() const;
    bool is_object() const;
    std::optional<JsonTape> field(std::string_view key) const;
    Utf8 text() const;

private:
    // A validated array of flat records keeps one span per row instead of
    // a token per key and value. Other documents and projections use yyjson.
    struct Records;
    using Item = std::shared_ptr<const yyjson_val>;
    using Rows = std::shared_ptr<const Records>;

    explicit JsonTape(Rows records)
        : value_(std::move(records)) {}

    explicit JsonTape(Item value)
        : value_(std::move(value)) {}
    struct Index;
    std::variant<Item, Rows> value_;
    Item root() const;
    mutable std::shared_ptr<Index> index_;
};

inline bool
json_string(const JsonTree& value) noexcept {
    const auto tag = value.tag();
    // The parser records ordinary strings that contain no escapes with a separate storage tag.
    return value.is_string()
           && (tag == jsoncons::semantic_tag::none || tag == jsoncons::semantic_tag::noesc);
}

py::object json_to_python(const JsonTree& value);
Value make_json(JsonTree value, std::optional<Bytes> source = std::nullopt);
const JsonTree& json_tree(const Value& value);
JsonTree json_from_python(py::handle value);
Value toml_from_json(const JsonTree& json);
std::string minify_valid_json(std::string_view source);

void bind_json(py::module_& module);

} // namespace syntwine
