#pragma once

#include <pybind11/pybind11.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace syntwine::binding {

namespace py = pybind11;

// Keep the pybind11 3.1 instance ABI in one place. A fast entry is only
// applicable to exact, initialized, single-layout instances; all other
// arguments go through the original descriptor and its overload machinery.
template <class T>
const T*
exact(PyObject* object, py::handle type) noexcept {
    if (reinterpret_cast<PyObject*>(Py_TYPE(object)) != type.ptr())
        return nullptr;
    const auto* head = reinterpret_cast<const py::detail::instance*>(object);
    return head->simple_layout && head->simple_holder_constructed
               ? static_cast<const T*>(head->simple_value_holder[0])
               : nullptr;
}

inline bool
uninitialized(PyObject* object, py::handle base) noexcept {
    if (!PyObject_TypeCheck(object, reinterpret_cast<PyTypeObject*>(base.ptr())))
        return false;
    const auto* instance = reinterpret_cast<const py::detail::instance*>(object);
    return instance->simple_layout && !instance->simple_value_holder[0];
}

// The fallback walks the registry for holders constructed by pybind11.
// Keep it out of the destructor of every by-value result.
Py_NO_INLINE inline void
release_registered(PyObject* self) noexcept {
    py::detail::pybind11_object_dealloc(self);
}

// By-value return types have no external native identity. Put their payload
// in the Python allocation instead of allocating and registering a second
// object. Normal pybind11 construction and Python subclasses retain their
// original holders and destructor.
template <class T>
struct Inline {
    py::detail::instance head;
    alignas(T) std::byte storage[sizeof(T)];

    static void
    destroy(PyObject* self) noexcept {
        auto* instance = reinterpret_cast<Inline*>(self);
        auto& head = instance->head;
        if (!head.simple_layout || head.simple_value_holder[0] != instance->storage) [[unlikely]]
            return release_registered(self);
        std::destroy_at(reinterpret_cast<T*>(instance->storage));
        if (head.weakrefs) [[unlikely]]
            PyObject_ClearWeakRefs(self);
        if (head.has_patients) [[unlikely]]
            py::detail::clear_patients(self);
        auto* type = Py_TYPE(self);
        type->tp_free(self);
        Py_DECREF(type);
    }

    static void
    setup(PyHeapTypeObject* heap) noexcept {
        heap->ht_type.tp_basicsize = sizeof(Inline);
        heap->ht_type.tp_dealloc = destroy;
    }

    static PyObject*
    allocate(PyTypeObject* type) noexcept {
        // Only this factory constructs the complete payload immediately.
        // Clear the binding header, leaving the C++ storage to its constructor.
        if (type->tp_alloc != PyType_GenericAlloc || PyType_IS_GC(type)) [[unlikely]]
            return type->tp_alloc(type, 0);
        auto* object = PyObject_New(PyObject, type);
        if (object)
            std::memset(
                reinterpret_cast<std::byte*>(object) + sizeof(PyObject),
                0,
                sizeof(py::detail::instance) - sizeof(PyObject)
            );
        return object;
    }

    template <class... Args>
    static PyObject*
    create(py::handle cls, Args&&... args) {
        auto* type = reinterpret_cast<PyTypeObject*>(cls.ptr());
        auto* object = allocate(type);
        if (!object)
            return nullptr;
        auto* instance = reinterpret_cast<Inline*>(object);
        auto& head = instance->head;
        head.simple_layout = true;
        head.simple_value_holder[0] = ::new (instance->storage) T{std::forward<Args>(args)...};
        return object;
    }
};

// A read-only member view owns its parent. The reverse link is borrowed
// and cleared before weakref callbacks can request a new view.
template <class T>
struct Member {
    Inline<T> value;
    PyObject* owner;
    PyObject** link;

    static void
    destroy(PyObject* self) noexcept {
        auto* member = reinterpret_cast<Member*>(self);
        auto* parent = member->owner;
        if (parent)
            *member->link = nullptr;
        Inline<T>::destroy(self);
        Py_XDECREF(parent);
    }

    static void
    setup(PyHeapTypeObject* heap) noexcept {
        heap->ht_type.tp_basicsize = sizeof(Member);
        heap->ht_type.tp_dealloc = destroy;
    }

    static py::object
    get(py::handle owner, const T& value, PyObject*& slot, py::handle cls) {
        if (slot)
            return py::reinterpret_borrow<py::object>(slot);
        auto* object = Inline<T>::create(cls, value);
        if (!object)
            throw py::error_already_set();
        auto* member = reinterpret_cast<Member*>(object);
        member->owner = Py_NewRef(owner.ptr());
        member->link = &slot;
        slot = object;
        return py::reinterpret_steal<py::object>(object);
    }
};

struct Method {
    PyMethodDef definition{};
    py::list types = py::list();

    template <class T>
    py::handle
    type() {
        return retain(py::type::handle_of<T>());
    }

    py::handle
    retain(py::handle cls) {
        types.append(cls);
        return cls;
    }

    py::handle
    keyword(const char* name) {
        auto key = py::reinterpret_steal<py::str>(PyUnicode_InternFromString(name));
        if (!key)
            throw py::error_already_set();
        return retain(key);
    }
};

// Match each exact Python class with its own native pointer type before
// converting to the common base. Python subclasses keep the generic entry.
template <class Base, class... Types>
class Receivers {
    std::array<py::handle, sizeof...(Types) + 1> classes_;

public:
    explicit Receivers(Method& method)
        : classes_{method.type<Types>()..., method.type<Base>()} {}

    py::handle
    base() const noexcept {
        return classes_.back();
    }

    const Base*
    operator()(PyObject* object) const noexcept {
        std::size_t i = 0;
        const Base* result;
        if (((result = exact<Types>(object, classes_[i++])) || ...))
            return result;
        return exact<Base>(object, base());
    }
};

// Source wrappers can participate in inheritance, callbacks and identity
// lookups. Unlike a result, they keep pybind11's normal registered holder.
template <class T>
struct Builder : Method {
    py::handle cls = type<T>();
    const py::detail::type_info* info = py::detail::get_type_info(typeid(T));

    bool
    fresh(PyObject* object) const noexcept {
        if (Py_TYPE(object) != info->type)
            return false;
        const auto* instance = reinterpret_cast<const py::detail::instance*>(object);
        return instance->simple_layout && !instance->simple_value_holder[0];
    }

    void
    initialize(PyObject* object, T value) const {
        auto* instance = reinterpret_cast<py::detail::instance*>(object);
        // Exact single-layout wrappers have one known holder. Keep the
        // pybind11 identity map and normal deallocator, skipping type discovery.
        using Holder = typename py::class_<T>::holder_type;
        static_assert(std::is_same_v<Holder, std::unique_ptr<T>>);
        auto holder = std::make_unique<T>(std::move(value));
        py::detail::value_and_holder slot(instance, info, 0, 0);
        py::detail::register_instance(instance, holder.get(), info);
        slot.value_ptr() = holder.get();
        slot.set_instance_registered();
        std::construct_at(std::addressof(slot.holder<Holder>()), std::move(holder));
        slot.set_holder_constructed();
    }

    PyObject*
    box(T value) const {
        auto* type = info->type;
        auto object = py::reinterpret_steal<py::object>(type->tp_alloc(type, 0));
        if (!object)
            return nullptr;
        auto* head = reinterpret_cast<py::detail::instance*>(object.ptr());
        head->simple_layout = true;
        head->owned = true;
        initialize(object.ptr(), std::move(value));
        return object.release().ptr();
    }
};

template <class Entry>
PyObject*
dispatch(PyObject* state, PyObject* const* args, Py_ssize_t n, PyObject* names) noexcept {
    auto* entry = static_cast<Entry*>(PyCapsule_GetPointer(PyTuple_GET_ITEM(state, 0), nullptr));
    if (!entry)
        return nullptr;
    try {
        if (auto* result = entry->invoke(args, n, names)) [[likely]]
            return result;
        if (PyErr_Occurred())
            return nullptr;
    } catch (...) {
        py::detail::try_translate_exceptions();
        return nullptr;
    }
    return PyObject_Vectorcall(PyTuple_GET_ITEM(state, 1), args, n, names);
}

// Keep the property contract and original getter for subclass/explicit
// calls. A normal attribute read has one receiver and no conversion policy.
template <class T, auto Get, class View>
PyObject*
read(PyObject* state, PyObject* const* args, Py_ssize_t n, PyObject* names) noexcept {
    if (n == 1
        && !names
        && reinterpret_cast<PyObject*>(Py_TYPE(args[0])) == PyTuple_GET_ITEM(state, 0)) {
        auto* instance = reinterpret_cast<py::detail::instance*>(args[0]);
        if (instance->simple_layout) {
            auto* value = static_cast<T*>(instance->simple_value_holder[0]);
            if (!value) {
                PyErr_SetString(PyExc_TypeError, "uninitialized value");
                return nullptr;
            }
            try {
                if constexpr (std::is_void_v<View>)
                    return std::invoke(Get, *value).release().ptr();
                else {
                    py::handle type(PyTuple_GET_ITEM(state, 2));
                    return std::invoke(Get, *value, py::handle(args[0]), type).release().ptr();
                }
            } catch (...) {
                py::detail::try_translate_exceptions();
                return nullptr;
            }
        }
    }
    return PyObject_Vectorcall(PyTuple_GET_ITEM(state, 1), args, n, names);
}

template <class T, auto Get, class View = void>
void
property(py::handle cls, const char* name) {
    static PyMethodDef
        def{"", _PyCFunction_CAST((read<T, Get, View>)), METH_FASTCALL | METH_KEYWORDS, nullptr};
    auto old = cls.attr(name);
    // Pin the member's Python type in the descriptor, alongside its getter.
    // A view read then needs no separate interpreter registry lookup.
    auto state = [&] {
        if constexpr (std::is_void_v<View>)
            return py::make_tuple(cls, old.attr("fget"));
        else
            return py::make_tuple(cls, old.attr("fget"), py::type::handle_of<View>());
    }();
    auto fn = py::reinterpret_steal<py::object>(
        PyCFunction_NewEx(&def, state.ptr(), cls.attr("__module__").ptr())
    );
    if (!fn)
        throw py::error_already_set();
    cls.attr(name) = py::type::of(old)(fn, py::none(), py::none(), old.attr("__doc__"));
}

template <class Entry, class... Args>
void
install(py::handle type, const char* name, Args... args) {
    auto* entry = new Entry{args...};
    py::capsule owner(entry, [](void* p) { delete static_cast<Entry*>(p); });
    auto method = type.attr(name);
    auto* original =
        reinterpret_cast<PyCFunctionObject*>(PyInstanceMethod_GET_FUNCTION(method.ptr()));
    entry->definition = {
        name,
        _PyCFunction_CAST(dispatch<Entry>),
        METH_FASTCALL | METH_KEYWORDS,
        original->m_ml->ml_doc
    };
    // Let Python's cyclic GC see every type retained by the descriptor.
    auto types = std::move(entry->types);
    auto state =
        py::make_tuple(owner, py::handle(reinterpret_cast<PyObject*>(original)), py::tuple(types));
    auto fn = py::reinterpret_steal<py::object>(
        PyCFunction_NewEx(&entry->definition, state.ptr(), original->m_module)
    );
    if (!fn)
        throw py::error_already_set();
    auto descriptor = py::reinterpret_steal<py::object>(PyInstanceMethod_New(fn.ptr()));
    if (!descriptor)
        throw py::error_already_set();
    type.attr(name) = descriptor;
}

// Borrow the spelling actually owned by the class dictionary. Attribute
// bytecode uses this interned name; an equal dynamic key takes normal lookup.
inline PyObject*
descriptor_key(PyTypeObject* type, const char* name, PyObject* descriptor) noexcept {
    for (auto* owner = type; owner; owner = owner->tp_base) {
        PyObject *key, *value;
        Py_ssize_t pos = 0;
        auto* dict = PyType_GetDict(owner);
        while (PyDict_Next(dict, &pos, &key, &value)) {
            if (PyUnicode_CheckExact(key) && PyUnicode_EqualToUTF8(key, name))
                return value == descriptor ? key : nullptr;
        }
    }
    return nullptr;
}

// Specialize a hot descriptor, not its result. CPython invalidates a
// heap type's version when the type or any base changes and before
// clearing a type dictionary. The guard keeps the borrowed descriptor
// live until it is pinned across the (possibly reentrant) descriptor call.
template <class T>
struct Access {
    inline static std::uintptr_t owner;
    inline static unsigned version;
    inline static PyObject* descriptor;
    inline static getattrofunc fallback;
    inline static PyObject* key;

    static PyObject*
    lookup(PyObject* self, PyObject* name) noexcept {
        auto* type = Py_TYPE(self);
        if (reinterpret_cast<std::uintptr_t>(type) != owner
            || type->tp_version_tag != version
            || name != key)
            return fallback(self, name);
        auto* attribute = Py_NewRef(descriptor);
        auto* result =
            Py_TYPE(attribute)->tp_descr_get(attribute, self, reinterpret_cast<PyObject*>(type));
        Py_DECREF(attribute);
        return result;
    }
};

template <class T>
void
specialize(py::handle cls, const char* name) {
#ifndef Py_GIL_DISABLED
    using Slot = Access<T>;
    auto* type = reinterpret_cast<PyTypeObject*>(cls.ptr());
    if (type->tp_getattro == Slot::lookup)
        return;
    PyType_Modified(type);
    py::object native = cls.attr(name);
    auto* key = descriptor_key(type, name, native.ptr());
    if (!key || !type->tp_version_tag || !Py_TYPE(native.ptr())->tp_descr_get)
        return;
    Slot::owner = reinterpret_cast<std::uintptr_t>(type);
    Slot::version = type->tp_version_tag;
    Slot::descriptor = native.ptr();
    Slot::fallback = type->tp_getattro;
    Slot::key = key;
    type->tp_getattro = Slot::lookup;
#endif
}

} // namespace syntwine::binding
