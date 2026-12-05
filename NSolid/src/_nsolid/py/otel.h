// Python values as OTLP's, for the log records and spans Python hands the
// agent. With the GIL.
#pragma once

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "opentelemetry/proto/common/v1/common.pb.h"

namespace nsolid::py {

// Strings longer than this are cut, on a character boundary.
constexpr size_t kMaxOtlpString = 64 * 1024;

// str, bool, int, float, bytes, None, and lists or tuples of them (at most
// three levels deep). False for anything else; never leaves a Python error.
bool ToAnyValue(PyObject* value, opentelemetry::proto::common::v1::AnyValue* out);

// A dict with str keys, or an iterable of (key, value) pairs. What can't be
// converted is left out.
void ToAttributes(
    PyObject* attributes,
    google::protobuf::RepeatedPtrField<opentelemetry::proto::common::v1::KeyValue>* out);

// A str as UTF-8, cut to kMaxOtlpString; empty for anything else.
std::string OtlpString(PyObject* value);

}  // namespace nsolid::py
