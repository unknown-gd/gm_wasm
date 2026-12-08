#pragma once

// Lua-free WebAssembly core: module loading, calls with deadlines, memory and globals.
// Every Instance method except terminate() must be called by one thread at a time.

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace gmwasm {

enum class Kind : uint8_t { i32, i64, f32, f64, v128, funcref, externref };

const char *kind_name(Kind kind);

struct Value {
    Kind kind = Kind::i32;
    union {
        int32_t i32;
        int64_t i64;
        float f32;
        double f64;
    } of {};

    static Value i32(int32_t v) {
        Value r;
        r.kind = Kind::i32;
        r.of.i32 = v;
        return r;
    }
    static Value i64(int64_t v) {
        Value r;
        r.kind = Kind::i64;
        r.of.i64 = v;
        return r;
    }
    static Value f32(float v) {
        Value r;
        r.kind = Kind::f32;
        r.of.f32 = v;
        return r;
    }
    static Value f64(double v) {
        Value r;
        r.kind = Kind::f64;
        r.of.f64 = v;
        return r;
    }
};

struct Signature {
    std::vector<Kind> params, results;
};

struct Export {
    enum class Type : uint8_t { function, table, memory, global };
    std::string name;
    Type type;
    Signature signature; // functions only
};

struct Import {
    std::string module, name;
    Signature signature;
};

// A host function: reads `args`, writes `results` (pre-sized, kinds set). Returning false traps
// the guest with `error`.
using HostFunction = std::function<bool(const std::vector<Value> &args, std::vector<Value> &results,
                                        std::string &error)>;

// Returns the host function for an import, or an empty function when it is not bound.
using Resolver = std::function<HostFunction(const Import &import, size_t index)>;

struct Options {
    uint32_t stack_size = 256 * 1024;
    uint32_t heap_size = 0;
    // Unbound `wasi_snapshot_preview1` imports are served by a sandboxed shim (no files,
    // no environment): stdout / stderr go to `output`, unknown calls return ENOSYS.
    bool wasi = true;
    std::function<void(int fd, std::string_view text)> output;
    // `.aot` files are native code: allow them only for trusted sources.
    bool allow_aot = false;
};

struct Features {
    const char *mode;
    bool aot, simd, wasi, threads, exceptions, tail_calls, memory64, gc;
};

Features features();

// Stops the deadline watchdog thread; call before the library is unloaded.
void shutdown();

class Instance {
public:
    using Duration = std::chrono::milliseconds;
    static constexpr Duration no_deadline {0};

    // Loads a `.wasm` (or, when built with AOT, a trusted `.aot`) module and instantiates it.
    static std::unique_ptr<Instance> load(std::string bytes, const Resolver &resolver,
                                          const Options &options, std::string &error);
    virtual ~Instance() = default;

    virtual const std::vector<Export> &exports() const = 0;
    virtual const std::vector<Import> &imports() const = 0;

    // Index of the exported function `name` in exports(), -1 when missing.
    virtual int function(std::string_view name) const = 0;

    // Arguments are converted to the parameter kinds by value (i32 <- i64 etc. truncate).
    virtual bool call(int function, const std::vector<Value> &args, std::vector<Value> &results,
                      Duration deadline, std::string &error) = 0;

    // `memory` empty selects the first exported memory.
    virtual bool read(std::string_view memory, uint64_t offset, uint64_t length, std::string &out,
                      std::string &error) = 0;
    virtual bool write(std::string_view memory, uint64_t offset, std::string_view data,
                       std::string &error) = 0;
    virtual bool memory_size(std::string_view memory, uint64_t &bytes, std::string &error) = 0;
    virtual bool grow(std::string_view memory, uint32_t pages, uint64_t &previous_pages,
                      std::string &error) = 0;
    virtual bool get_global(std::string_view name, Value &value, std::string &error) = 0;
    virtual bool set_global(std::string_view name, const Value &value, std::string &error) = 0;

    // Thread-safe: aborts the running call (if any) with "terminated".
    virtual void terminate() = 0;

    // Thread-safe: true once the running call was terminated or ran past its deadline.
    // Host functions that block (waiting for Lua) poll it to give up.
    virtual bool interrupted() const = 0;
};

// Converts a value to another kind, the way the browser coerces JS numbers.
Value convert(const Value &value, Kind kind);

} // namespace gmwasm
