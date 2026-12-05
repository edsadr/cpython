#include "py/otel.h"

#include <string>

namespace nsolid::py {

namespace {

namespace common = opentelemetry::proto::common::v1;

std::string Cut(const char* s, size_t n) {
  if (n <= kMaxOtlpString) return std::string(s, n);
  size_t end = kMaxOtlpString;
  // Back up to the start of a UTF-8 character.
  while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) end--;
  return std::string(s, end);
}

bool Convert(PyObject* v, common::AnyValue* out, int depth) {
  if (v == Py_None) return true;  // an empty AnyValue
  if (PyBool_Check(v)) {
    out->set_bool_value(v == Py_True);
    return true;
  }
  if (PyLong_Check(v)) {
    int overflow = 0;
    long long n = PyLong_AsLongLongAndOverflow(v, &overflow);
    if (overflow != 0 || (n == -1 && PyErr_Occurred())) {
      PyErr_Clear();
      PyObject* s = PyObject_Str(v);  // too big for int64: as text
      if (s == nullptr) {
        PyErr_Clear();
        return false;
      }
      out->set_string_value(OtlpString(s));
      Py_DECREF(s);
      return true;
    }
    out->set_int_value(n);
    return true;
  }
  if (PyFloat_Check(v)) {
    out->set_double_value(PyFloat_AS_DOUBLE(v));
    return true;
  }
  if (PyUnicode_Check(v)) {
    out->set_string_value(OtlpString(v));
    return true;
  }
  if (PyBytes_Check(v)) {
    out->set_bytes_value(Cut(PyBytes_AS_STRING(v), PyBytes_GET_SIZE(v)));
    return true;
  }
  if ((PyList_Check(v) || PyTuple_Check(v)) && depth < 3) {
    PyObject* seq = PySequence_Fast(v, "");
    if (seq == nullptr) {
      PyErr_Clear();
      return false;
    }
    auto* array = out->mutable_array_value();
    Py_ssize_t n = PySequence_Fast_GET_SIZE(seq);
    for (Py_ssize_t i = 0; i < n; i++) {
      common::AnyValue item;
      if (Convert(PySequence_Fast_GET_ITEM(seq, i), &item, depth + 1)) {
        *array->add_values() = std::move(item);
      }
    }
    Py_DECREF(seq);
    return true;
  }
  return false;
}

void AddAttribute(PyObject* key, PyObject* value,
                  google::protobuf::RepeatedPtrField<common::KeyValue>* out) {
  if (!PyUnicode_Check(key)) return;
  common::AnyValue v;
  if (!Convert(value, &v, 0)) return;
  auto* kv = out->Add();
  kv->set_key(OtlpString(key));
  *kv->mutable_value() = std::move(v);
}

}  // namespace

std::string OtlpString(PyObject* value) {
  if (value == nullptr || !PyUnicode_Check(value)) return {};
  Py_ssize_t n = 0;
  const char* s = PyUnicode_AsUTF8AndSize(value, &n);
  if (s == nullptr) {
    // Lone surrogates: replaced rather than lost.
    PyErr_Clear();
    PyObject* b = PyUnicode_AsEncodedString(value, "utf-8", "replace");
    if (b == nullptr) {
      PyErr_Clear();
      return {};
    }
    std::string out = Cut(PyBytes_AS_STRING(b), PyBytes_GET_SIZE(b));
    Py_DECREF(b);
    return out;
  }
  return Cut(s, static_cast<size_t>(n));
}

bool ToAnyValue(PyObject* value, common::AnyValue* out) { return Convert(value, out, 0); }

void ToAttributes(PyObject* attributes, google::protobuf::RepeatedPtrField<common::KeyValue>* out) {
  if (attributes == nullptr || attributes == Py_None) return;
  if (PyDict_Check(attributes)) {
    PyObject *key, *value;
    Py_ssize_t pos = 0;
    // A dict made for this call, so it can't change under the walk.
    while (PyDict_Next(attributes, &pos, &key, &value)) AddAttribute(key, value, out);
    return;
  }
  PyObject* it = PyObject_GetIter(attributes);
  if (it == nullptr) {
    PyErr_Clear();
    return;
  }
  while (PyObject* pair = PyIter_Next(it)) {
    if (PyTuple_Check(pair) && PyTuple_GET_SIZE(pair) == 2) {
      AddAttribute(PyTuple_GET_ITEM(pair, 0), PyTuple_GET_ITEM(pair, 1), out);
    }
    Py_DECREF(pair);
  }
  PyErr_Clear();
  Py_DECREF(it);
}

}  // namespace nsolid::py
