#include "syntwine/detail/formats/json.hpp"

#include "syntwine/detail/formats/json_records.hpp"

#include <yyjson.h>

#include <array>
#include <charconv>
#include <concepts>
#include <cstdint>
#include <cstring>

namespace syntwine {
namespace {

using Member = JsonTree::object::value_type;
using Tag = jsoncons::semantic_tag;

template <class Result, class T>
Result
numeric(T value) {
    if constexpr (std::same_as<Result, JsonTree>)
        return JsonTree(std::move(value));
    else if constexpr (std::integral<T>)
        return py::int_(value);
    else if constexpr (std::floating_point<T>)
        return py::float_(value);
    else
        return json_to_python(value);
}

template <bool terminated>
bool
decimal(std::string_view token, double& value) {
#if !defined(JSONCONS_HAS_STD_FROM_CHARS) || !JSONCONS_HAS_STD_FROM_CHARS
    // Backends using strtod_l need a terminator. The tape supplies one;
    // a record field can end inside its read-only backing store.
    if constexpr (!terminated) {
        const std::string raw(token);
        return static_cast<bool>(jsoncons::decstr_to_double(raw.data(), raw.size(), value));
    }
#endif
    return static_cast<bool>(jsoncons::decstr_to_double(token.data(), token.size(), value));
}

template <class Result, class Integer, bool terminated>
Result
parse_number(std::string_view token) {
    Integer value;
    const auto* end = token.data() + token.size();
    const auto result = std::from_chars(token.data(), end, value);
    if (result.ec == std::errc{} && result.ptr == end)
        return numeric<Result>(value);
    // Both representations have checked the grammar. Follow the same
    // decimal conversion and out-of-range tags as jsoncons.
    double real{};
    if (result.ptr != end && decimal<terminated>(token, real))
        return numeric<Result>(real);
    return numeric<Result>(JsonTree::parse(token));
}

template <class Result, bool terminated>
Result
number(std::string_view token) {
    return token.front() == '-' ? parse_number<Result, std::int64_t, terminated>(token)
                                : parse_number<Result, std::uint64_t, terminated>(token);
}

JsonTree tree(const yyjson_val* item);

JsonTree
array(const yyjson_val* item) {
    JsonTree out(jsoncons::json_array_arg);
    out.reserve(yyjson_get_len(item));
    auto it = yyjson_arr_iter_with(item);
    while (const auto* element = yyjson_arr_iter_next(&it))
        out.push_back(tree(element));
    return out;
}

JsonTree
object(const yyjson_val* item) {
    const auto count = yyjson_get_len(item);
    JsonTree out(jsoncons::json_object_arg);
    out.reserve(count);
    std::optional<JsonIndex<const Member>> index;
    if (count > 16)
        index.emplace(count);
    auto it = yyjson_obj_iter_with(item);
    while (auto* key = yyjson_obj_iter_next(&it)) {
        const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
        const auto* value = yyjson_obj_iter_get_val(key);
        if (!index) {
            out.try_emplace(name, tree(value));
            continue;
        }
        auto& slot = (*index)[name];
        if (slot)
            continue;
        JsonPolicy::append_unique(out, name, tree(value));
        slot = &*(out.object_range().end() - 1);
    }
    return out;
}

JsonTree
tree(const yyjson_val* item) {
    const auto n = yyjson_get_len(item);
    switch (yyjson_get_type(item)) {
    case YYJSON_TYPE_RAW: {
        const std::string_view token(yyjson_get_raw(item), n);
        return number<JsonTree, true>(token);
    }
    case YYJSON_TYPE_STR: {
        const auto tag = yyjson_get_subtype(item) == YYJSON_SUBTYPE_NOESC ? Tag::noesc : Tag::none;
        return JsonTree(yyjson_get_str(item), n, tag);
    }
    case YYJSON_TYPE_NULL:
        return JsonTree::null();
    case YYJSON_TYPE_BOOL:
        return yyjson_get_bool(item);
    case YYJSON_TYPE_ARR:
        return array(item);
    case YYJSON_TYPE_OBJ:
        return object(item);
    default:
        std::unreachable();
    }
}

// Short strings from a strict UTF-8 tape are common in translated catalogs.
// A leading byte >= C4 guarantees a code point above Latin-1. Thus the
// canonical Python representation is two bytes per character unless a
// supplementary code point requires the general decoder.
Py_NO_INLINE py::object
bmp(std::string_view text) {
    Py_UCS2 data[256];
    Py_ssize_t n = 0;
    const auto* p = reinterpret_cast<const unsigned char*>(text.data());
    const auto* end = p + text.size();
    while (p != end) {
        const auto c = *p++;
        unsigned value;
        if (c < 0x80)
            value = c;
        else if (c >= 0xe0 && c < 0xf0) {
            value = (c & 0xf) << 12 | (p[0] & 0x3f) << 6 | (p[1] & 0x3f);
            p += 2;
        } else if (c < 0xe0)
            value = (c & 0x1f) << 6 | (*p++ & 0x3f);
        else
            return py::str(text);
        data[n++] = static_cast<Py_UCS2>(value);
    }
    auto* out = PyUnicode_New(n, 65535);
    if (!out)
        throw py::error_already_set();
    std::memcpy(PyUnicode_2BYTE_DATA(out), data, n * sizeof(Py_UCS2));
    return py::reinterpret_steal<py::object>(out);
}

py::object
unicode(std::string_view text) {
    if (!text.empty() && text.size() <= 256 && static_cast<unsigned char>(text.front()) >= 0xc4)
        return bmp(text);
    return py::str(text);
}

// Scoped to a single Python projection. Position predicts the key in
// consecutive records; nested objects and reordered columns compare bytes.
class Keys {
    struct Entry {
        std::string_view name;
        py::object text;
    };

    std::array<Entry, 32> entries_;

public:
    py::object
    lookup(std::string_view name, std::size_t pos) {
        if (pos >= entries_.size())
            return py::str(name);
        auto& slot = entries_[pos];
        if (!slot.text || slot.name != name)
            slot = {name, py::str(name)};
        return slot.text;
    }
};

py::object
project(const yyjson_val* item, Keys& keys) {
    switch (yyjson_get_type(item)) {
    case YYJSON_TYPE_RAW:
        return number<py::object, true>({yyjson_get_raw(item), yyjson_get_len(item)});
    case YYJSON_TYPE_STR:
        return unicode({yyjson_get_str(item), yyjson_get_len(item)});
    case YYJSON_TYPE_BOOL:
        return py::bool_(yyjson_get_bool(item));
    case YYJSON_TYPE_NULL:
        return py::none();
    case YYJSON_TYPE_ARR: {
        py::list result(yyjson_get_len(item));
        auto it = yyjson_arr_iter_with(item);
        Py_ssize_t index = 0;
        while (const auto* value = yyjson_arr_iter_next(&it)) {
            PyList_SET_ITEM(result.ptr(), index, project(value, keys).release().ptr());
            ++index;
        }
        return result;
    }
    case YYJSON_TYPE_OBJ: {
        py::dict result;
        auto it = yyjson_obj_iter_with(item);
        std::size_t pos = 0;
        while (auto* key = yyjson_obj_iter_next(&it)) {
            auto name = keys.lookup({yyjson_get_str(key), yyjson_get_len(key)}, pos++);
            auto* value = yyjson_obj_iter_get_val(key);
            // Duplicates keep the first value. Skip potentially throwing
            // conversions (including Python's integer digit limit) entirely.
            if ((yyjson_is_ctn(value) || yyjson_is_raw(value)) && result.contains(name))
                continue;
            auto projected = project(value, keys);
            if (PyDict_SetDefaultRef(result.ptr(), name.ptr(), projected.ptr(), nullptr) < 0)
                throw py::error_already_set();
        }
        return result;
    }
    default:
        std::unreachable();
    }
}

std::shared_ptr<const yyjson_val>
read_tape(std::string_view input) {
    std::shared_ptr<const yyjson_doc> doc(
        yyjson_read(input.data(), input.size(), YYJSON_READ_NUMBER_AS_RAW),
        yyjson_doc_free
    );
    if (!doc)
        return {};
    // Aliasing owners let any projected child outlive the parent view.
    auto* root = yyjson_doc_get_root(doc.get());
    return {std::move(doc), root};
}

} // namespace

struct JsonTape::Records {
    Bytes source;
    records::Index spans;
    records::Row pattern;

    static py::object
    scalar(records::Hole type, std::string_view token) {
        if (type == records::Hole::text)
            return unicode(token);
        if (type == records::Hole::literal) {
            if (token.front() == 'n')
                return py::none();
            return py::bool_(token.front() == 't');
        }
        return number<py::object, false>(token);
    }

    py::object
    project() const {
        struct Column {
            py::object key;
            std::size_t prefix, width;
            records::Hole type;
        };

        std::vector<Column> columns;
        columns.reserve(pattern.fields.size());
        JsonIndex<const records::Field> seen(pattern.fields.size());
        for (const auto& field : pattern.fields) {
            auto& first = seen[field.name];
            auto name = first ? py::object{} : py::object(py::str(field.name));
            columns.push_back({std::move(name), field.prefix.size(), 0, field.type});
            first = &field;
        }
        const auto text = source.view();
        py::list result(spans.size());
        Py_ssize_t j = 0;
        spans.visit([&](const auto span, bool repeated) {
            auto* p = text.data() + span.start;
            const auto* end = p + span.length;
            py::dict values;
            // The run mask fixed every delimiter and excluded unescaped
            // string terminators. Only scalar rows need fresh field widths.
            for (auto& field : columns) {
                p += field.prefix;
                const auto* start = p;
                if (repeated)
                    p += field.width;
                else {
                    p = records::scan(field.type, p, end);
                    field.width = p - start;
                }
                const auto& key = field.key;
                if (!key)
                    continue;
                auto value = scalar(field.type, {start, p});
                if (PyDict_SetItem(values.ptr(), key.ptr(), value.ptr()) < 0)
                    throw py::error_already_set();
            }
            PyList_SET_ITEM(result.ptr(), j, values.release().ptr());
            ++j;
        });
        return result;
    }

    static Item
    materialize(std::string_view text) {
        // Only fully validated, shallow JSON reaches this point.
        auto parsed = read_tape(text);
        if (!parsed)
            throw std::bad_alloc();
        return parsed;
    }
};

std::optional<JsonTape>
JsonTape::read(const Bytes& source) {
    const auto input = source.view();
    if (input.size() < 256)
        return {};
    if (input.size() >= 8192 && input.size() <= UINT32_MAX) {
        records::Row pattern;
        if (auto spans = records::parse(input, pattern); !spans.empty())
            return JsonTape(
                std::make_shared<const Records>(source, std::move(spans), std::move(pattern))
            );
    }
    if (auto item = read_tape(input))
        return JsonTape(std::move(item));
    return {};
}

std::optional<std::size_t>
JsonTape::rows() const {
    if (const auto* records = std::get_if<Rows>(&value_))
        return (*records)->spans.size();
    return {};
}

JsonTape
JsonTape::row(std::size_t index) const {
    const auto& records = *std::get<Rows>(value_);
    const auto span = records.spans[index];
    return JsonTape(records.materialize(records.source.view().substr(span.start, span.length)));
}

JsonTape::Item
JsonTape::root() const {
    if (const auto* item = std::get_if<Item>(&value_))
        return *item;
    const auto& records = *std::get<Rows>(value_);
    return records.materialize(records.source.view());
}

py::object
JsonTape::to_python() const {
    if (const auto* records = std::get_if<Rows>(&value_))
        return (*records)->project();
    Keys keys;
    return project(root().get(), keys);
}

JsonTree
JsonTape::decode() const {
    return tree(root().get());
}

bool
JsonTape::is_object() const {
    const auto* item = std::get_if<Item>(&value_);
    return item && yyjson_is_obj(item->get());
}

Utf8
JsonTape::text() const {
    auto* v = std::get<Item>(value_).get();
    if (!yyjson_is_str(v))
        throw Error(ErrorCode::type, "JSON value is not a string");
    return Utf8(std::string(yyjson_get_str(v), yyjson_get_len(v)));
}

static std::string_view
tape_key(const yyjson_val& name) {
    return {yyjson_get_str(&name), yyjson_get_len(&name)};
}

struct JsonTape::Index {
    JsonIndex<yyjson_val, tape_key> keys;

    explicit Index(const yyjson_val* object)
        : keys(yyjson_obj_size(object)) {
        auto it = yyjson_obj_iter_with(object);
        while (auto* key = yyjson_obj_iter_next(&it)) {
            auto& first = keys[tape_key(*key)];
            if (!first)
                first = key;
        }
    }

    yyjson_val*
    find(std::string_view name) {
        auto* key = keys[name];
        return key ? yyjson_obj_iter_get_val(key) : nullptr;
    }
};

std::optional<JsonTape>
JsonTape::field(std::string_view key) const {
    const auto& owner = std::get<Item>(value_);
    auto* root = owner.get();
    if (!index_ && yyjson_obj_size(root) > JsonTree::object::bloom_bytes)
        index_ = std::make_shared<Index>(root);
    const auto* child = index_ ? index_->find(key) : yyjson_obj_getn(root, key.data(), key.size());
    if (!child)
        return {};
    return JsonTape(Item(owner, child));
}

} // namespace syntwine
