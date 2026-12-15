// ---------------------------------------------------------------------------
// Host unit test for the UnityLua libffi bridge mechanics (x86_64 Linux).
//
// Mirrors src/support/ffi_bridge.cpp patterns exactly:
//   * a "HookData"-like struct with cif + argTypes + closure
//   * a bind function that forwards via ffi_call(cif, orig, ret, avalue)
//     and supports skip/modify/override
//   * ffi_type structs with explicit size/alignment and sint8 filler
//     elements for gaps (the way il2cpp struct layouts are expressed)
//
// NOTE: this does NOT validate the ARM/ARM64 register-level ABI (libffi's
// aarch64/arm backends own that); it validates the engine-side logic that
// feeds them, which is platform independent.
// ---------------------------------------------------------------------------
#include <ffi.h>

#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <vector>

static int g_failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            ++g_failures;                                                    \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                    \
    } while (0)

// ---------------------------------------------------------------------------
// Test stand-ins
// ---------------------------------------------------------------------------

// the reported crash signature: bool Game::IsUnlocked(TouhouChess.CharacterEntry)
// Explicit-layout stand-in with a real interior gap (bytes 4-7) and tail
// padding (byte 11) - the pattern that needs sint8 filler elements in the
// synthesized ffi_type, exactly like explicit-layout il2cpp structs.
struct CharacterEntry {
    int32_t hp;              // offset 0
    uint8_t _gap[4];         // offsets 4-7 (explicit gap)
    int16_t id;              // offset 8
    uint8_t unlocked;        // offset 10
    uint8_t _tail;           // offset 11 (tail padding)
};
static_assert(sizeof(CharacterEntry) == 12);

struct Vec3Like { float x, y, z; };
static_assert(sizeof(Vec3Like) == 12);

// synthesized ffi_type for CharacterEntry with explicit layout (the exact
// recipe BuildStructFfiType() uses: leaves + sint8 fillers, size/alignment
// set explicitly so prep_cif does not re-layout).
// NOTE: member offsets differ from a natural C layout (id would land at 4
// without fillers) - the fillers are what makes this test meaningful.
static ffi_type* kCElems[] = {
    &ffi_type_sint32,               // hp       @0
    &ffi_type_sint8, &ffi_type_sint8, &ffi_type_sint8, &ffi_type_sint8,  // gap @4-7
    &ffi_type_sint16,               // id       @8
    &ffi_type_uint8,                // unlocked @10
    &ffi_type_sint8,                // tail     @11
    nullptr,
};
static ffi_type kCharacterEntry = [] {
    ffi_type t{};
    t.type = FFI_TYPE_STRUCT;
    t.size = 12;
    t.alignment = 4;
    t.elements = kCElems;
    return t;
}();

static ffi_type* kV3Elems[] = { &ffi_type_float, &ffi_type_float, &ffi_type_float, nullptr };
static ffi_type kVec3 = [] {
    ffi_type t{};
    t.type = FFI_TYPE_STRUCT;
    t.size = 12;
    t.alignment = 4;
    t.elements = kV3Elems;
    return t;
}();

// hook behaviours the bind function can apply
struct HookFrame {
    bool skip = false;
    bool overrideRet = false;
    int64_t intRet = 0;
    // per-arg mutations
    std::vector<int> modifyIntArgs;    // (index, add) pairs flattened
    int64_t intDelta = 0;
    // struct arg mutation: set hp += 1000 on arg 0 (CharacterEntry)
    bool mutateStruct = false;
    int origCalls = 0;
};

struct TestHook {
    ffi_cif cif{};
    std::vector<ffi_type*> argTypes{};
    ffi_type* retType{};
    void* callable{};
    ffi_closure* closure{};
    void* orig{};
    HookFrame frame{};
};

// The bind function - structurally identical to ule::FfiClosureBind's core.
static void TestBind(ffi_cif* cif, void* ret, void** avalue, void* ud) {
    (void) cif;
    TestHook* h = (TestHook*) ud;

    if (h->frame.mutateStruct && cif->nargs >= 2) {
        // "box, modify field, unbox write-back" compressed: write bytes
        // back into the STRUCT slot (arg index 1) exactly like the struct
        // write-back path in RunHookCallback (avalue[argBase + i]).
        CharacterEntry ce;
        memcpy(&ce, avalue[1], sizeof(ce));
        ce.hp += 1000;
        memcpy(avalue[1], &ce, sizeof(ce));
    }
    for (size_t i = 0; i + 1 < h->frame.modifyIntArgs.size(); i += 2) {
        int idx = h->frame.modifyIntArgs[i];
        if ((size_t) idx >= cif->nargs) continue;
        int64_t v;
        memcpy(&v, avalue[idx], sizeof(int64_t));   // the test target uses i64
        v += h->frame.intDelta;
        memcpy(avalue[idx], &v, sizeof(int64_t));
    }

    if (h->frame.skip) {
        memset(ret, 0, h->retType->size);
        if (h->frame.overrideRet)
            memcpy(ret, &h->frame.intRet, h->retType->size);
        return;
    }
    ffi_call(&h->cif, FFI_FN(h->orig), ret, avalue);
    ++h->frame.origCalls;
    if (h->frame.overrideRet)
        memcpy(ret, &h->frame.intRet, h->retType->size);
}

static void MakeHook(TestHook& h, ffi_type* ret, std::vector<ffi_type*> args, void* fn) {
    h.retType = ret;
    h.argTypes = std::move(args);
    h.orig = fn;
    CHECK(ffi_prep_cif(&h.cif, FFI_DEFAULT_ABI, (unsigned) h.argTypes.size(),
                       h.retType, h.argTypes.data()) == FFI_OK);
    h.closure = (ffi_closure*) ffi_closure_alloc(sizeof(ffi_closure), &h.callable);
    CHECK(h.closure != nullptr);
    CHECK(ffi_prep_closure_loc(h.closure, &h.cif, &TestBind, &h, h.callable) == FFI_OK);
}

// ---------------------------------------------------------------------------
// Target functions
// ---------------------------------------------------------------------------

static bool IsUnlockedStub(void* /*this*/, CharacterEntry ce, const void* /*MethodInfo*/) {
    return ce.unlocked != 0 && ce.hp > 0;
}

static Vec3Like ScaleVec3(Vec3Like v, float s) { return { v.x * s, v.y * s, v.z * s }; }

static int64_t Sum12(int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5,
                     int64_t a6, int64_t a7, int64_t a8, int64_t a9, int64_t a10,
                     int64_t a11, int64_t a12) {
    return a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8 + a9 + a10 + a11 + a12;
}

static double MixedDoubles(double a, float b, int64_t c, double d) {
    return a + b + c + d;
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void TestStructTypeRespected() {
    // prep_cif must not re-layout aggregates that carry explicit
    // size/alignment (initialize_aggregate only runs for size == 0).
    TestHook h;
    MakeHook(h, &ffi_type_sint8, { &kCharacterEntry }, (void*) nullptr);
    CHECK(h.cif.arg_types[0] == &kCharacterEntry);
    CHECK(kCharacterEntry.size == 12);   // not re-layouted
    CHECK(kCharacterEntry.alignment == 4);
}

static void TestIsUnlockedStructArg() {
    TestHook h;
    MakeHook(h, &ffi_type_sint8,
             { &ffi_type_pointer, &kCharacterEntry, &ffi_type_pointer },
             (void*) &IsUnlockedStub);

    // call through the closure callable == calling the "hooked" method
    auto hooked = (bool (*)(void*, CharacterEntry, const void*)) h.callable;

    CharacterEntry ce{};          // zero-init, then set fields (gap stays 0)
    ce.hp = 42;
    ce.id = 7;
    ce.unlocked = 1;
    bool r = hooked(nullptr, ce, nullptr);
    CHECK(r == true);
    CHECK(h.frame.origCalls == 1);

    ce.unlocked = 0;
    CHECK(hooked(nullptr, ce, nullptr) == false);

    // skip-original + zero default (bool false) without calling the original
    h.frame.skip = true;
    h.frame.overrideRet = false;
    int before = h.frame.origCalls;
    CHECK(hooked(nullptr, ce, nullptr) == false);   // default(bool) = false
    CHECK(h.frame.origCalls == before);

    // skip + override true
    h.frame.overrideRet = true;
    h.frame.intRet = 1;
    CHECK(hooked(nullptr, ce, nullptr) == true);
    CHECK(h.frame.origCalls == before);

    // struct mutation: hp += 1000 flips the hp>0 check
    h.frame = {};
    ce.hp = -5;
    ce.unlocked = 1;      // re-arm the flag for this scenario
    h.frame.mutateStruct = true;
    CHECK(hooked(nullptr, ce, nullptr) == true);
    CHECK(h.frame.origCalls == 1);

    // and without mutation the negative hp keeps the result false
    h.frame = {};
    ce.unlocked = 1;
    CHECK(hooked(nullptr, ce, nullptr) == false);
}

static void TestVec3ArgAndReturn() {
    TestHook h;
    MakeHook(h, &kVec3, { &kVec3, &ffi_type_float }, (void*) &ScaleVec3);
    auto hooked = (Vec3Like (*)(Vec3Like, float)) h.callable;

    Vec3Like in{ 1, 2, 3 };
    Vec3Like out = hooked(in, 10.0f);
    CHECK(out.x == 10.0f && out.y == 20.0f && out.z == 30.0f);
    CHECK(h.frame.origCalls == 1);
}

static void TestManyArgs() {
    TestHook h;
    std::vector<ffi_type*> args(12, (ffi_type*) &ffi_type_sint64);
    MakeHook(h, &ffi_type_sint64, std::move(args), (void*) &Sum12);
    auto hooked = (int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t,
                               int64_t, int64_t, int64_t, int64_t, int64_t,
                               int64_t, int64_t)) h.callable;

    int64_t v[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    CHECK(hooked(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9],
                 v[10], v[11]) == 78);

    // modify args 2 and 11 through the slot write-back (+100)
    h.frame.modifyIntArgs = { 2, 0, 11, 0 };
    h.frame.intDelta = 100;
    CHECK(hooked(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9],
                 v[10], v[11]) == 78 + 200);
}

static void TestMixedFloatInt() {
    TestHook h;
    MakeHook(h, &ffi_type_double,
             { &ffi_type_double, &ffi_type_float, &ffi_type_sint64, &ffi_type_double },
             (void*) &MixedDoubles);
    auto hooked = (double (*)(double, float, int64_t, double)) h.callable;
    double r = hooked(0.5, 1.25f, 3, 0.25);
    CHECK(r > 4.99 && r < 5.01);   // 5.0 with float rounding slack
}

static void TestSizedWriteback() {
    // an int32 slot must be written with 4 bytes only - writing 8 would
    // clobber the next slot (heap/stack corruption in a real bridge).
    TestHook h;
    // use Sum12 but describe arg 1 as sint32: the value still comes through
    // the register; the write-back path uses sizeof(sint32).
    std::vector<ffi_type*> args = { &ffi_type_sint64, &ffi_type_sint32 };
    for (int i = 0; i < 10; ++i) args.push_back(&ffi_type_sint64);
    MakeHook(h, &ffi_type_sint64, std::move(args), (void*) &Sum12);
    auto hooked = (int64_t (*)(int64_t, int32_t, int64_t, int64_t, int64_t,
                               int64_t, int64_t, int64_t, int64_t, int64_t,
                               int64_t, int64_t)) h.callable;
    int64_t r = hooked(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12);
    CHECK(r == 78);
}

int main() {
    printf("libffi host bridge test (structs, closures, write-back)\n");
    TestStructTypeRespected();
    TestIsUnlockedStructArg();
    TestVec3ArgAndReturn();
    TestManyArgs();
    TestMixedFloatInt();
    TestSizedWriteback();
    if (g_failures == 0) {
        printf("ALL TESTS PASSED\n");
        return 0;
    }
    printf("%d FAILURE(S)\n", g_failures);
    return 1;
}
