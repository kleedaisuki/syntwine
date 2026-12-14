#include "syntwine/detail/formats/json.hpp"

#include <jsoncons_ext/jsonpath/jsonpath.hpp>

#include <algorithm>
#include <cmath>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

namespace syntwine {

using Json = JsonTree;
using Tag = jsoncons::semantic_tag;
using Member = Json::object::value_type;

py::object
json_to_python(const Json& value) {
    switch (value.tag()) {
    case Tag::bigint:
        return py::module_::import("builtins").attr("int")(py::str(value.as_string_view()));
    case Tag::bigdec:
        return py::module_::import("builtins").attr("float")(py::str(value.as_string_view()));
    default:
        break;
    }
    switch (value.type()) {
    case jsoncons::json_type::object: {
        py::dict result;
        for (const auto& item : value.object_range())
            result[py::str(item.key())] = json_to_python(item.value());
        return result;
    }
    case jsoncons::json_type::array: {
        py::list result(value.size());
        Py_ssize_t i = 0;
        for (const auto& element : value.array_range()) {
            PyList_SET_ITEM(result.ptr(), i, json_to_python(element).release().ptr());
            ++i;
        }
        return result;
    }
    case jsoncons::json_type::string:
        return py::str(value.as_string_view());
    case jsoncons::json_type::boolean:
        return py::bool_(value.as<bool>());
    case jsoncons::json_type::int64:
        return py::int_(value.as<std::int64_t>());
    case jsoncons::json_type::uint64:
        return py::int_(value.as<std::uint64_t>());
    case jsoncons::json_type::float64:
        return py::float_(value.as<double>());
    case jsoncons::json_type::null:
        return py::none();
    default:
        throw Error(ErrorCode::type, "unsupported native JSON value");
    }
}

namespace {

struct FieldEdit {
    std::string name;
    std::optional<Json> value;
};

struct ElementEdit {
    std::size_t index;
    std::optional<Json> value;
};

using Change = std::variant<FieldEdit, ElementEdit, std::vector<Json>>;

Json
edit_object(const Json& base, std::vector<Change>& pending) {
    // A replacement keeps its slot. A remove followed by a set creates a
    // new slot at the position of that set, even if it is overwritten again.
    struct Update {
        FieldEdit* first = nullptr;
        FieldEdit* last = nullptr;
        bool removed = false;
    };

    std::unordered_map<std::string_view, Update> fields;
    fields.reserve(pending.size());
    for (auto& step : pending | std::views::reverse) {
        auto& field = std::get<FieldEdit>(step);
        auto& update = fields[field.name];
        if (!field.value) {
            update = {.removed = true};
            continue;
        }
        if (!update.first)
            update.first = &field;
        update.last = &field;
    }

    Json result(jsoncons::json_object_arg);
    result.reserve(base.size() + fields.size());
    for (const auto& member : base.object_range()) {
        const auto it = fields.find(member.key());
        if (it == fields.end()) {
            JsonPolicy::append_unique(result, member.key(), member.value());
            continue;
        }
        auto& update = it->second;
        if (update.removed)
            continue;
        JsonPolicy::append_unique(result, member.key(), std::move(*update.last->value));
        update.first = nullptr;
    }
    for (auto& step : pending | std::views::reverse) {
        auto& field = std::get<FieldEdit>(step);
        auto& update = fields.at(field.name);
        if (update.first == &field)
            JsonPolicy::append_unique(result, field.name, std::move(*update.last->value));
    }
    return result;
}

Json
edit_array(const Json& base, std::vector<Change>& pending, std::size_t length) {
    auto result = base;
    result.reserve(length);
    for (auto& step : pending | std::views::reverse) {
        if (auto* items = std::get_if<std::vector<Json>>(&step)) {
            for (auto& item : *items)
                result.push_back(std::move(item));
            continue;
        }
        auto& entry = std::get<ElementEdit>(step);
        if (entry.value)
            result[entry.index] = std::move(*entry.value);
        else
            result.erase(result.array_range().begin() + static_cast<std::ptrdiff_t>(entry.index));
    }
    return result;
}

// Resolve operands and check bounds at the original node. Only tree copying
// is deferred; the root kind and logical array length suffice for edits.
class JsonView {
    struct Edit {
        std::shared_ptr<Edit> previous;
        std::size_t length;
        Change change;
    };

public:
    explicit JsonView(std::shared_ptr<const Json> base)
        : base_(std::move(base)) {}

    bool
    is_object() const {
        return base_->is_object();
    }

    bool
    is_array() const {
        return base_->is_array();
    }

    std::size_t
    length() const {
        return edits_ ? edits_->length : base_->size();
    }

    void
    add(std::size_t length, Change change) {
        edits_ = std::make_shared<Edit>(std::move(edits_), length, std::move(change));
    }

    const std::shared_ptr<const Json>&
    read() const {
        if (edits_)
            base_ = std::make_shared<const Json>(apply(std::move(edits_)));
        return base_;
    }

    Json
    copy() const {
        return edits_ ? apply(edits_) : *base_;
    }

private:
    Json
    apply(std::shared_ptr<Edit> edit) const {
        const auto size = edit->length;
        std::vector<Change> pending;
        for (; edit; edit = edit->previous) {
            if (edit.use_count() == 1)
                pending.push_back(std::move(edit->change));
            else
                pending.push_back(edit->change);
        }
        return is_object() ? edit_object(*base_, pending) : edit_array(*base_, pending, size);
    }

    mutable std::shared_ptr<const Json> base_;
    mutable std::shared_ptr<Edit> edits_;
};

struct JsonValue final : FormatValue {
    using Contents = std::variant<JsonView, JsonTape>;

    JsonValue(
        Contents value,
        std::optional<Bytes> original = {},
        std::optional<unsigned> indent = {}
    )
        : contents(std::move(value)),
          source(std::move(original)),
          indentation(indent) {}

    const JsonView&
    view() const {
        if (const auto* tape = std::get_if<JsonTape>(&contents)) {
            auto tree = std::make_shared<const Json>(tape->decode());
            contents.emplace<JsonView>(std::move(tree));
        }
        return std::get<JsonView>(contents);
    }

    Json
    copy() const {
        // A consumer like sort_keys needs an owned tree. Decode directly into
        // that copy, keeping the parsed input available to other branches.
        if (const auto* tape = std::get_if<JsonTape>(&contents))
            return tape->decode();
        return std::get<JsonView>(contents).copy();
    }

    Kind
    kind() const noexcept override {
        return Kind::json;
    }

    Bytes
    serialize_bytes() const override {
        return source ? *source : Bytes(serialize());
    }

    std::string
    serialize() const override {
        if (source)
            return std::string(source->view());
        std::string result;
        const auto& tree = view().read();
        try {
            if (indentation) {
                // jsoncons uses an 8-bit indent width; produce general widths without a lossy cast.
                const auto width = *indentation > 255 ? 1 : static_cast<std::uint8_t>(*indentation);
                tree->dump(
                    result,
                    jsoncons::json_options{}.indent_size(width),
                    jsoncons::indenting::indent
                );
                if (*indentation > 255)
                    result = widen_indent(result, *indentation);
            } else {
                tree->dump(result);
            }
        } catch (const jsoncons::json_exception& e) {
            throw Error(ErrorCode::serialization, e.what());
        }
        return result;
    }

    py::object
    to_python() const override {
        if (const auto* tape = std::get_if<JsonTape>(&contents))
            return tape->to_python();
        return json_to_python(*view().read());
    }

    static std::string
    widen_indent(std::string_view encoded, unsigned width) {
        std::string result;
        for (std::size_t pos = 0; pos < encoded.size();) {
            const auto start = pos;
            while (pos < encoded.size() && encoded[pos] == ' ')
                ++pos;
            const auto end = encoded.find('\n', pos);
            result.append((pos - start) * width, ' ');
            if (end == std::string_view::npos) {
                result.append(encoded.substr(pos));
                break;
            }
            result.append(encoded.substr(pos, end - pos + 1));
            pos = end + 1;
        }
        return result;
    }

    const Json*
    field(const Json& tree, std::string_view name) const {
        if (!index && tree.size() > Json::object::bloom_bytes && scanned / tree.size() >= 16) {
            index = std::make_unique<JsonIndex<const Member>>(tree.size());
            for (const auto& entry : tree.object_range())
                (*index)[entry.key()] = &entry;
        }
        if (index) {
            const auto* entry = (*index)[name];
            return entry ? &entry->value() : nullptr;
        }
        const auto it = tree.find(name);
        scanned += static_cast<std::size_t>(it - tree.object_range().begin());
        return it == tree.object_range().end() ? nullptr : &it->value();
    }

    mutable Contents contents;
    std::optional<Bytes> source;
    std::optional<unsigned> indentation;
    mutable std::size_t scanned = 0;
    mutable std::unique_ptr<JsonIndex<const Member>> index;
};

const JsonValue&
json_document(const Value& value) {
    if (const auto* native = std::get_if<std::shared_ptr<const FormatValue>>(&value))
        if (const auto* json = dynamic_cast<const JsonValue*>(native->get()))
            return *json;
    throw Error(ErrorCode::type, "expected a JSON value");
}

Value
parse_json(const Bytes& source) {
    py::gil_scoped_release release;
    if (!source.characters())
        throw Error(ErrorCode::parse, "JSON source must be valid UTF-8");
    try {
        if (auto tape = JsonTape::read(source))
            return std::make_shared<const JsonValue>(std::move(*tape), source);
        // Preserve the established parser's syntax diagnostics and depth policy.
        auto tree = Json::parse(source.view(), jsoncons::json_options{}.allow_comments(false));
        return make_json(std::move(tree), source);
    } catch (const jsoncons::ser_error& e) {
        throw Error(
            ErrorCode::parse,
            e.what(),
            std::to_string(e.line()) + ":" + std::to_string(e.column())
        );
    }
}

Json json_from_python_impl(py::handle value, std::unordered_set<PyObject*>& stack);

Json
json_container(py::handle value, std::unordered_set<PyObject*>& stack) {
    if (py::isinstance<py::dict>(value)) {
        Json result(jsoncons::json_object_arg);
        const auto mapping = py::reinterpret_borrow<py::dict>(value);
        result.reserve(mapping.size());
        // A str subclass can redefine equality, making distinct keys equal in UTF-8.
        bool unique = true;
        for (const auto& [key, child] : mapping) {
            if (!py::isinstance<py::str>(key))
                throw Error(ErrorCode::type, "JSON object keys must be str");
            auto item = json_from_python_impl(child, stack);
            const auto name = python_utf8(key);
            unique = unique && PyUnicode_CheckExact(key.ptr());
            if (unique)
                JsonPolicy::append_unique(result, name, std::move(item));
            else
                result.try_emplace(name, std::move(item));
        }
        return result;
    }
    Json result(jsoncons::json_array_arg);
    auto sequence = py::reinterpret_borrow<py::sequence>(value);
    result.reserve(sequence.size());
    for (auto child : sequence)
        result.push_back(json_from_python_impl(child, stack));
    return result;
}

Json
json_integer(py::handle value) {
    int overflow = 0;
    const auto signed_value = PyLong_AsLongLongAndOverflow(value.ptr(), &overflow);
    if (PyErr_Occurred())
        throw py::error_already_set();
    if (!overflow)
        return signed_value;
    if (overflow > 0) {
        const auto unsigned_value = PyLong_AsUnsignedLongLong(value.ptr());
        if (!PyErr_Occurred())
            return unsigned_value;
        PyErr_Clear();
    }
    // A Python int subclass may override __str__, so normalize before converting.
    const auto as_int = py::module_::import("builtins").attr("int")(value);
    return Json(py::cast<std::string>(py::str(as_int)), Tag::bigint);
}

Json
json_from_python_impl(py::handle value, std::unordered_set<PyObject*>& stack) {
    if (value.is_none())
        return Json::null();
    if (py::isinstance<py::bool_>(value))
        return py::cast<bool>(value);
    if (py::isinstance<py::int_>(value))
        return json_integer(value);
    if (py::isinstance<py::float_>(value)) {
        const auto number = py::cast<double>(value);
        if (!std::isfinite(number))
            throw Error(ErrorCode::serialization, "JSON has no non-finite numbers");
        return number;
    }
    if (py::isinstance<py::str>(value))
        return Json(python_utf8(value));
    if (!py::isinstance<py::dict>(value)
        && !py::isinstance<py::list>(value)
        && !py::isinstance<py::tuple>(value))
        throw Error(ErrorCode::type, "expected JSON-compatible mapping, sequence or scalar");
    if (stack.size() >= 1024 || !stack.insert(value.ptr()).second)
        throw Error(ErrorCode::type, "cyclic or excessively nested JSON value");
    auto result = json_container(value, stack);
    stack.erase(value.ptr());
    return result;
}

Json
json_from_value(const Value& value) {
    if (const auto* formatted = std::get_if<std::shared_ptr<const FormatValue>>(&value);
        formatted && (*formatted)->kind() == Kind::json)
        return json_document(value).copy();
    if (const auto* text = std::get_if<Utf8>(&value))
        return Json(text->view());
    if (std::holds_alternative<std::monostate>(value))
        return Json::null();
    if (const auto* object = std::get_if<py::object>(&value)) {
        py::gil_scoped_acquire gil;
        return json_from_python(*object);
    }
    throw Error(ErrorCode::type, "expected JSON-compatible value");
}

struct JsonKey {
    std::variant<std::string, std::int64_t> value;

    std::optional<std::size_t>
    index(std::size_t size) const {
        const auto* number = std::get_if<std::int64_t>(&value);
        if (!number)
            throw Error(ErrorCode::type, "JSON array indexing requires an integer");
        if (*number >= 0)
            return static_cast<std::uint64_t>(*number) < size
                       ? std::optional(static_cast<std::size_t>(*number))
                       : std::nullopt;
        const auto from_end = std::uint64_t{0} - static_cast<std::uint64_t>(*number);
        return from_end <= size ? std::optional(size - from_end) : std::nullopt;
    }

    const std::string&
    name() const {
        if (const auto* str = std::get_if<std::string>(&value))
            return *str;
        throw Error(ErrorCode::type, "JSON object indexing requires a string");
    }

    std::string
    display() const {
        if (const auto* number = std::get_if<std::int64_t>(&value))
            return "[" + std::to_string(*number) + "]";
        return std::get<std::string>(value);
    }
};

JsonKey
json_key(Session& session, py::handle operand) {
    // Literal keys need no intermediate document buffer. Decode them at the
    // operation, just like a key computed by another node.
    if (PyUnicode_CheckExact(operand.ptr()))
        return {std::string(python_utf8(operand))};
    const auto key = session.resolve(operand);
    if (const auto* text = std::get_if<Utf8>(&key))
        return {std::string(text->view())};
    auto v = json_from_value(key);
    if (json_string(v))
        return {v.as_string()};
    if (v.is_int64())
        return {v.as<std::int64_t>()};
    throw Error(ErrorCode::type, "JSON key must be a string or integer");
}

const Json*
get(const JsonValue& doc, const Json& tree, const JsonKey& key) {
    if (tree.is_object())
        return doc.field(tree, key.name());
    if (tree.is_array()) {
        const auto index = key.index(tree.size());
        return index ? &tree[*index] : nullptr;
    }
    throw Error(ErrorCode::type, "expected a JSON array or object");
}

void
update(JsonView& view, const JsonKey& key, std::optional<Json> value = {}) {
    if (view.is_object()) {
        view.add(0, FieldEdit{key.name(), std::move(value)});
        return;
    }
    if (!view.is_array())
        throw Error(ErrorCode::type, "expected a JSON array or object");
    const auto length = view.length();
    const auto index = key.index(length);
    if (value) {
        if (!index)
            throw Error(ErrorCode::operation, "JSON array index out of bounds");
        view.add(length, ElementEdit{*index, std::move(value)});
    } else if (index) {
        view.add(length - 1, ElementEdit{*index, std::nullopt});
    }
}

void merge(Json& left, Json& right, std::string_view policy, std::vector<std::string_view>& path);

void
merge_objects(
    Json& left,
    Json& right,
    std::string_view policy,
    std::vector<std::string_view>& path
) {
    std::optional<JsonIndex<Member>> index;
    if (right.size() > 16 && left.size() + right.size() > Json::object::bloom_bytes) {
        // Reserve before borrowing members. The incoming keys are distinct,
        // so only entries that already existed can cause conflicts.
        left.reserve(left.size() + right.size());
        index.emplace(left.size());
        for (auto& field : left.object_range())
            (*index)[field.key()] = &field;
    }
    auto find = [&](std::string_view key) -> Member* {
        if (index)
            return (*index)[key];
        auto it = left.find(key);
        return it == left.object_range().end() ? nullptr : &*it;
    };
    for (auto& item : right.object_range()) {
        const auto& key = item.key();
        auto* existing = find(key);
        if (!existing) {
            JsonPolicy::append_unique(left, key, std::move(item.value()));
            continue;
        }
        path.push_back(key);
        merge(existing->value(), item.value(), policy, path);
        path.pop_back();
    }
}

void
merge(Json& left, Json& right, std::string_view policy, std::vector<std::string_view>& path) {
    if (left.is_object() && right.is_object())
        return merge_objects(left, right, policy, path);
    if (policy == "right")
        left = std::move(right);
    else if (policy == "error" && left != right) {
        std::string message = "conflicting JSON merge values at $";
        for (const auto key : path) {
            message += '[';
            Json(key).dump(message);
            message += ']';
        }
        throw Error(ErrorCode::operation, std::move(message));
    }
}

void
sort_keys(Json& tree) {
    if (tree.is_array()) {
        for (auto& element : tree.array_range())
            sort_keys(element);
        return;
    }
    if (!tree.is_object())
        return;
    auto members = tree.object_range();
    if (tree.size() > 1)
        std::sort(members.begin(), members.end(), [](const auto& a, const auto& b) {
            return a.key() < b.key();
        });
    for (auto& item : members)
        sort_keys(item.value());
}

void
append_dependencies(std::vector<NodePtr>& refs, py::handle value) {
    auto operands = dependencies(value);
    refs.insert(refs.end(), operands.begin(), operands.end());
}

std::optional<Value>
project(const JsonValue& doc, const JsonKey& key, Kind kind) {
    const auto* tape = std::get_if<JsonTape>(&doc.contents);
    if (auto rows = tape ? tape->rows() : std::nullopt) {
        auto index = key.index(*rows);
        if (!index)
            return {};
        if (kind == Kind::text)
            throw Error(ErrorCode::type, "JSON value is not a string");
        return std::make_shared<const JsonValue>(tape->row(*index));
    }
    if (tape && tape->is_object()) {
        auto item = tape->field(key.name());
        if (!item)
            return {};
        if (kind == Kind::text)
            return item->text();
        return std::make_shared<const JsonValue>(std::move(*item));
    }
    const auto& tree = doc.view().read();
    const auto* item = get(doc, *tree, key);
    if (!item)
        return {};
    if (kind == Kind::json)
        return std::make_shared<const JsonValue>(JsonView{std::shared_ptr<const Json>(tree, item)});
    if (!json_string(*item))
        throw Error(ErrorCode::type, "JSON value is not a string");
    return Utf8(item->as_string());
}

NodePtr
json_get(const JSON& source, py::object key, const py::args& defaults, Kind result_type) {
    if (defaults.size() > 1)
        throw py::type_error("get accepts at most one default");
    auto refs = std::vector<NodePtr>{source.node};
    append_dependencies(refs, key);
    append_dependencies(refs, defaults);
    py::object default_value = defaults.empty() ? py::object{} : snapshot(defaults[0]);
    return make_node(
        result_type == Kind::text ? "json.get_text" : "json.get",
        result_type,
        std::move(refs),
        [node = source.node,
         key = std::move(key),
         default_value = std::move(default_value),
         result_type](Session& s) -> Value {
            const auto input = s.eval(node);
            const auto& doc = json_document(input);
            const auto resolved_key = json_key(s, key);
            if (auto item = project(doc, resolved_key, result_type))
                return std::move(*item);
            if (!default_value)
                throw Error(
                    ErrorCode::operation,
                    "JSON key or index not found: " + resolved_key.display()
                );
            auto fallback = s.resolve(default_value);
            if (result_type == Kind::json)
                return make_json(json_from_value(fallback));
            if (!std::holds_alternative<Utf8>(fallback))
                throw Error(ErrorCode::type, "JSON get_text default must be text");
            return fallback;
        }
    );
}

NodePtr
json_filter(const JSON& source, py::object fn) {
    return make_node(
        "json.filter",
        Kind::json,
        {source.node},
        [node = source.node, fn = std::move(fn)](Session& session) {
            const auto input = session.eval(node);
            const auto& tree = json_tree(input);
            auto keep = [&](const Json& value) {
                py::gil_scoped_acquire gil;
                const auto result = session.call_one(fn, json_to_python(value), "json.filter");
                const auto truth = PyObject_IsTrue(result.ptr());
                if (truth < 0)
                    throw py::error_already_set();
                return truth != 0;
            };
            if (tree.is_array()) {
                Json out(jsoncons::json_array_arg);
                for (const auto& item : tree.array_range())
                    if (keep(item))
                        out.push_back(item);
                return make_json(std::move(out));
            }
            if (tree.is_object()) {
                Json out(jsoncons::json_object_arg);
                for (const auto& item : tree.object_range())
                    if (keep(item.value()))
                        JsonPolicy::append_unique(out, item.key(), item.value());
                return make_json(std::move(out));
            }
            throw Error(ErrorCode::type, "JSON filter requires an array or object");
        },
        false
    );
}

} // namespace

Value
make_json(JsonTree value, std::optional<Bytes> source) {
    auto root = std::make_shared<const Json>(std::move(value));
    return std::make_shared<const JsonValue>(JsonView{std::move(root)}, std::move(source));
}

const JsonTree&
json_tree(const Value& value) {
    return *json_document(value).view().read();
}

JsonTree
json_from_python(py::handle value) {
    std::unordered_set<PyObject*> stack;
    return json_from_python_impl(value, stack);
}

std::string
minify_valid_json(std::string_view source) {
    if (source.starts_with("\xef\xbb\xbf"))
        source.remove_prefix(3);
    std::string result;
    result.reserve(source.size());
    bool quoted = false;
    bool escaped = false;
    for (char c : source) {
        if (quoted) {
            result.push_back(c);
            if (escaped)
                escaped = false;
            else if (c == '\\')
                escaped = true;
            else if (c == '"')
                quoted = false;
        } else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            result.push_back(c);
            quoted = c == '"';
        }
    }
    return result;
}

void
bind_json(py::module_& module) {
    register_format(Kind::json, parse_json, [](py::handle value) {
        return make_json(json_from_python(value));
    });
    py::class_<JSON, Source>(module, "JSON")
        .def(
            py::init([](py::str input) {
                return JSON(make_node(
                    "json.parse",
                    Kind::json,
                    {},
                    [input = std::move(input)](Session& s) {
                        const auto raw = s.resolve(input);
                        return parse_json(Bytes(std::get<Utf8>(raw)));
                    },
                    true,
                    {},
                    {},
                    "parse.json"
                ));
            }),
            py::arg("value")
        )
        .def_static(
            "from_value",
            [](py::object value) {
                value = snapshot(value);
                auto refs = dependencies(value);
                return JSON(make_node(
                    "json.from_value",
                    Kind::json,
                    std::move(refs),
                    [value = std::move(value)](Session& s) {
                        return make_json(json_from_value(s.resolve(value)));
                    }
                ));
            },
            py::arg("value")
        )
        .def(
            "get",
            [](const JSON& self, py::object key, const py::args& defaults) {
                return JSON(json_get(self, std::move(key), defaults, Kind::json));
            },
            py::arg("key")
        )
        .def(
            "get_text",
            [](const JSON& self, py::object key, const py::args& defaults) {
                return Text(json_get(self, std::move(key), defaults, Kind::text));
            },
            py::arg("key")
        )
        .def(
            "set",
            [](const JSON& self, py::object key, py::object value) {
                value = snapshot(value);
                auto refs = std::vector<NodePtr>{self.node};
                append_dependencies(refs, key);
                append_dependencies(refs, value);
                return JSON(make_node(
                    "json.set",
                    Kind::json,
                    std::move(refs),
                    [node = self.node, key = std::move(key), value = std::move(value)](Session& s) {
                        auto view = json_document(s.eval(node)).view();
                        update(view, json_key(s, key), json_from_value(s.resolve(value)));
                        return std::make_shared<const JsonValue>(std::move(view));
                    }
                ));
            },
            py::arg("key"),
            py::arg("value")
        )
        .def(
            "remove",
            [](const JSON& self, py::object key) {
                auto refs = std::vector<NodePtr>{self.node};
                append_dependencies(refs, key);
                return JSON(make_node(
                    "json.remove",
                    Kind::json,
                    std::move(refs),
                    [node = self.node, key = std::move(key)](Session& s) {
                        auto view = json_document(s.eval(node)).view();
                        update(view, json_key(s, key));
                        return std::make_shared<const JsonValue>(std::move(view));
                    }
                ));
            },
            py::arg("key")
        )
        .def(
            "merge",
            [](const JSON& self, py::object other, std::string conflict) {
                other = snapshot(other);
                auto refs = std::vector<NodePtr>{self.node};
                append_dependencies(refs, other);
                return JSON(make_node(
                    "json.merge",
                    Kind::json,
                    std::move(refs),
                    [node = self.node,
                     other = std::move(other),
                     conflict = std::move(conflict)](Session& s) {
                        if (conflict != "left" && conflict != "right" && conflict != "error")
                            throw Error(
                                ErrorCode::operation,
                                "JSON conflict policy must be left, right or error"
                            );
                        const auto input = s.eval(node);
                        auto incoming = json_from_value(s.resolve(other));
                        py::gil_scoped_release release;
                        auto tree = json_document(input).copy();
                        std::vector<std::string_view> path;
                        merge(tree, incoming, conflict, path);
                        return make_json(std::move(tree));
                    },
                    true,
                    {},
                    {},
                    "merge"
                ));
            },
            py::arg("other"),
            py::kw_only(),
            py::arg("conflict") = "right"
        )
        .def(
            "select",
            [](const JSON& self, py::object path) {
                auto refs = std::vector<NodePtr>{self.node};
                append_dependencies(refs, path);
                return JSON(make_node(
                    "json.select",
                    Kind::json,
                    std::move(refs),
                    [node = self.node, path = std::move(path)](Session& s) {
                        const auto input = s.eval(node);
                        const auto query = s.resolve(path);
                        const auto* text = std::get_if<Utf8>(&query);
                        if (!text)
                            throw Error(ErrorCode::type, "JSONPath expression must be a string");
                        py::gil_scoped_release release;
                        try {
                            return make_json(
                                jsoncons::jsonpath::json_query(json_tree(input), text->data())
                            );
                        } catch (const jsoncons::jsonpath::jsonpath_error& e) {
                            throw Error(
                                ErrorCode::operation,
                                e.what(),
                                std::to_string(e.line()) + ":" + std::to_string(e.column())
                            );
                        }
                    }
                ));
            },
            py::arg("path")
        )
        .def(
            "filter",
            [](const JSON& self, py::object predicate) {
                return JSON(json_filter(self, std::move(predicate)));
            },
            py::arg("predicate")
        )
        .def(
            "append_array",
            [](const JSON& self, py::args values) {
                auto refs = std::vector<NodePtr>{self.node};
                auto frozen = snapshot(values);
                append_dependencies(refs, frozen);
                return JSON(make_node(
                    "json.append_array",
                    Kind::json,
                    std::move(refs),
                    [node = self.node, values = std::move(frozen)](Session& s) {
                        auto view = json_document(s.eval(node)).view();
                        if (!view.is_array())
                            throw Error(ErrorCode::type, "JSON append_array requires an array");
                        std::vector<Json> items;
                        items.reserve(py::len(values));
                        for (const auto item : py::reinterpret_borrow<py::tuple>(values))
                            items.push_back(json_from_value(s.resolve(item)));
                        const auto length = view.length() + items.size();
                        view.add(length, std::move(items));
                        return std::make_shared<const JsonValue>(std::move(view));
                    }
                ));
            }
        )
        .def(
            "sort_keys",
            [](const JSON& self) {
                return JSON(make_node(
                    "json.sort_keys",
                    Kind::json,
                    {self.node},
                    [node = self.node](Session& s) {
                        const auto input = s.eval(node);
                        py::gil_scoped_release release;
                        auto tree = json_document(input).copy();
                        sort_keys(tree);
                        return make_json(std::move(tree));
                    }
                ));
            }
        )
        .def(
            "pretty",
            [](const JSON& self, unsigned indent) {
                return JSON(make_node(
                    "json.pretty",
                    Kind::json,
                    {self.node},
                    [node = self.node, indent](Session& s) -> Value {
                        return std::make_shared<const JsonValue>(
                            json_document(s.eval(node)).contents,
                            std::nullopt,
                            indent
                        );
                    }
                ));
            },
            py::arg("indent") = 2
        )
        .def(
            "minify",
            [](const JSON& self) {
                return JSON(make_node(
                    "json.minify",
                    Kind::json,
                    {self.node},
                    [node = self.node](Session& s) {
                        const auto input = s.eval(node);
                        py::gil_scoped_release release;
                        const auto& json = json_document(input);
                        std::optional<Bytes> compact;
                        if (json.source)
                            compact.emplace(minify_valid_json(json.source->view()));
                        return Value(
                            std::make_shared<const JsonValue>(json.contents, std::move(compact))
                        );
                    }
                ));
            }
        )
        .def("to_toml", [](const JSON& self) {
            return TOML(
                make_node("json.to_toml", Kind::toml, {self.node}, [node = self.node](Session& s) {
                    return toml_from_json(json_tree(s.eval(node)));
                })
            );
        });
}

} // namespace syntwine
