// ---------------------------------------------------------------------------
// Mono/IL2CPP type enum constants (stable numeric values across all supported
// Unity versions). Shared by signature.cpp and the ffi layer so neither has
// to spell raw hex codes.
// ---------------------------------------------------------------------------
#pragma once

namespace ule::mono {

enum Type : unsigned int {
    kEnd        = 0x00,
    kVoid       = 0x01,
    kBoolean    = 0x02,
    kChar       = 0x03,
    kI1         = 0x04,
    kU1         = 0x05,
    kI2         = 0x06,
    kU2         = 0x07,
    kI4         = 0x08,
    kU4         = 0x09,
    kI8         = 0x0a,
    kU8         = 0x0b,
    kR4         = 0x0c,
    kR8         = 0x0d,
    kString     = 0x0e,
    kPtr        = 0x0f,
    kByRef      = 0x10,
    kValueType  = 0x11,
    kClass      = 0x12,
    kVar        = 0x13,
    kArray      = 0x14,
    kGenericInst= 0x15,
    kTypeByRef  = 0x16,
    kI          = 0x18,
    kU          = 0x19,
    kFnPtr      = 0x1b,
    kObject     = 0x1c,
    kSzArray    = 0x1d,
    kMVar       = 0x1e,
    kCModReqD   = 0x1f,
    kInternal   = 0x21,
    kModifier   = 0x40,
    kSentinel   = 0x41,
    kPinned     = 0x45,
};

// FIELD_ATTRIBUTE_STATIC
constexpr unsigned int kFieldStatic = 0x0010;
// METHOD_ATTRIBUTE_STATIC
constexpr unsigned int kMethodStatic = 0x0010;

} // namespace ule::mono
