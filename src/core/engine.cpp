#include "engine.hpp"

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <wasm_export.h>

namespace gmwasm {

const char *kind_name(Kind kind) {
    switch (kind) {
    case Kind::i32:
        return "i32";
    case Kind::i64:
        return "i64";
    case Kind::f32:
        return "f32";
    case Kind::f64:
        return "f64";
    case Kind::v128:
        return "v128";
    case Kind::funcref:
        return "funcref";
    default:
        return "externref";
    }
}

namespace {

Kind to_kind(wasm_valkind_t kind) {
    switch (kind) {
    case WASM_I32:
        return Kind::i32;
    case WASM_I64:
        return Kind::i64;
    case WASM_F32:
        return Kind::f32;
    case WASM_F64:
        return Kind::f64;
    case WASM_V128:
        return Kind::v128;
    case WASM_FUNCREF:
        return Kind::funcref;
    default:
        return Kind::externref;
    }
}

Signature signature_of(wasm_func_type_t type) {
    Signature signature;
    for (uint32_t i = 0; i < wasm_func_type_get_param_count(type); ++i)
        signature.params.push_back(to_kind(wasm_func_type_get_param_valkind(type, i)));
    for (uint32_t i = 0; i < wasm_func_type_get_result_count(type); ++i)
        signature.results.push_back(to_kind(wasm_func_type_get_result_valkind(type, i)));
    return signature;
}

bool is_number(Kind kind) {
    return kind <= Kind::f64;
}

double as_double(const Value &value) {
    switch (value.kind) {
    case Kind::i32:
        return value.of.i32;
    case Kind::i64:
        return static_cast<double>(value.of.i64);
    case Kind::f32:
        return value.of.f32;
    default:
        return value.of.f64;
    }
}

// Raw native slots hold one 64-bit cell per value.
Value from_slot(Kind kind, uint64_t slot) {
    Value value;
    value.kind = kind;
    std::memcpy(&value.of, &slot, sizeof(value.of));
    return value;
}

uint64_t to_slot(const Value &value) {
    uint64_t slot = 0;
    std::memcpy(&slot, &value.of, value.kind == Kind::i32 || value.kind == Kind::f32 ? 4 : 8);
    return slot;
}

wasm_val_t to_wasm(const Value &value) {
    wasm_val_t v {};
    switch (value.kind) {
    case Kind::i32:
        v.kind = WASM_I32;
        v.of.i32 = value.of.i32;
        break;
    case Kind::i64:
        v.kind = WASM_I64;
        v.of.i64 = value.of.i64;
        break;
    case Kind::f32:
        v.kind = WASM_F32;
        v.of.f32 = value.of.f32;
        break;
    default:
        v.kind = WASM_F64;
        v.of.f64 = value.of.f64;
        break;
    }
    return v;
}

Value from_wasm(const wasm_val_t &v) {
    switch (v.kind) {
    case WASM_I32:
        return Value::i32(v.of.i32);
    case WASM_I64:
        return Value::i64(v.of.i64);
    case WASM_F32:
        return Value::f32(v.of.f32);
    default:
        return Value::f64(v.of.f64);
    }
}

// WAMR prefixes trap messages ("Exception: unreachable") when spreading them through the cluster.
std::string clean_exception(const char *exception) {
    std::string text = exception ? exception : "unknown trap";
    static const std::string prefix = "Exception: ";
    while (text.compare(0, prefix.size(), prefix) == 0)
        text.erase(0, prefix.size());
    return text;
}

struct Runtime {
    bool ready = wasm_runtime_init();
    ~Runtime() {
        if (ready)
            wasm_runtime_destroy();
    }
};

Runtime &runtime() {
    static Runtime instance;
    return instance;
}

// `wasm_runtime_register_natives_raw` is process-global: loads register, resolve and unregister
// under this lock so concurrent loads never see each other's bindings.
std::mutex &link_mutex() {
    static std::mutex mutex;
    return mutex;
}

class InstanceImpl;

// Fires `wasm_runtime_terminate` for calls that outlive their deadline.
class Watchdog {
public:
    using Clock = std::chrono::steady_clock;

    uint64_t arm(InstanceImpl *instance, Clock::time_point deadline) {
        std::lock_guard lock(mutex_);
        if (!thread_.joinable())
            thread_ = std::thread([this] { run(); });
        const uint64_t token = next_++;
        entries_.emplace(token, Entry {deadline, instance});
        wake_.notify_one();
        return token;
    }

    // After disarm returns the watchdog never fires for `token`.
    void disarm(uint64_t token) {
        std::lock_guard lock(mutex_);
        entries_.erase(token);
    }

    void stop() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_one();
        if (thread_.joinable())
            thread_.join();
        std::lock_guard lock(mutex_);
        stopping_ = false;
    }

    ~Watchdog() { stop(); }

private:
    struct Entry {
        Clock::time_point deadline;
        InstanceImpl *instance;
    };

    void run();

    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread thread_;
    std::map<uint64_t, Entry> entries_;
    uint64_t next_ = 1;
    bool stopping_ = false;
};

Watchdog &watchdog() {
    static Watchdog instance;
    return instance;
}

struct ImportSlot;
using RawHandler = void (*)(wasm_exec_env_t env, uint64_t *slots, ImportSlot &slot);

struct ImportSlot {
    Signature signature;
    HostFunction host; // user binding
    RawHandler raw {}; // shim binding
    const Options *options {};
    std::string module, name;
};

class InstanceImpl final : public Instance {
public:
    ~InstanceImpl() override {
        if (env_)
            wasm_runtime_destroy_exec_env(env_);
        if (inst_)
            wasm_runtime_deinstantiate(inst_);
        if (module_)
            wasm_runtime_unload(module_);
    }

    bool open(std::string bytes, const Resolver &resolver, const Options &options,
              std::string &error);

    const std::vector<Export> &exports() const override { return exports_; }
    const std::vector<Import> &imports() const override { return imports_; }

    int function(std::string_view name) const override {
        for (size_t i = 0; i < exports_.size(); ++i)
            if (exports_[i].type == Export::Type::function && exports_[i].name == name)
                return static_cast<int>(i);
        return -1;
    }

    bool call(int index, const std::vector<Value> &args, std::vector<Value> &results,
              Duration deadline, std::string &error) override;

    bool read(std::string_view memory, uint64_t offset, uint64_t length, std::string &out,
              std::string &error) override {
        char *base = span(memory, offset, length, error);
        if (!base)
            return false;
        out.assign(base + offset, length);
        return true;
    }

    bool write(std::string_view memory, uint64_t offset, std::string_view data,
               std::string &error) override {
        char *base = span(memory, offset, data.size(), error);
        if (!base)
            return false;
        if (!data.empty())
            std::memcpy(base + offset, data.data(), data.size());
        return true;
    }

    bool memory_size(std::string_view memory, uint64_t &bytes, std::string &error) override {
        auto handle = find_memory(memory, error);
        if (!handle)
            return false;
        bytes = wasm_memory_get_cur_page_count(handle) * wasm_memory_get_bytes_per_page(handle);
        return true;
    }

    bool grow(std::string_view memory, uint32_t pages, uint64_t &previous,
              std::string &error) override {
        auto handle = find_memory(memory, error);
        if (!handle)
            return false;
        previous = wasm_memory_get_cur_page_count(handle);
        if (!wasm_memory_enlarge(handle, pages)) {
            error = "memory growth failed";
            return false;
        }
        return true;
    }

    bool get_global(std::string_view name, Value &value, std::string &error) override {
        wasm_global_inst_t global {};
        if (!find_global(name, global, error))
            return false;
        value.kind = to_kind(global.kind);
        std::memcpy(&value.of,
                    global.global_data,
                    global.kind == WASM_I64 || global.kind == WASM_F64 ? 8 : 4);
        return true;
    }

    bool set_global(std::string_view name, const Value &value, std::string &error) override {
        wasm_global_inst_t global {};
        if (!find_global(name, global, error))
            return false;
        if (!global.is_mutable) {
            error = "global '" + std::string(name) + "' is immutable";
            return false;
        }
        const Value converted = convert(value, to_kind(global.kind));
        std::memcpy(global.global_data,
                    &converted.of,
                    global.kind == WASM_I64 || global.kind == WASM_F64 ? 8 : 4);
        return true;
    }

    void terminate() override {
        killed_ = true;
        if (inst_)
            wasm_runtime_terminate(inst_);
    }

    bool interrupted() const override { return killed_ || deadline_hit_; }

    void fire_deadline() {
        deadline_hit_ = true;
        wasm_runtime_terminate(inst_);
    }

private:
    wasm_memory_inst_t find_memory(std::string_view name, std::string &error) {
        const std::string key = name.empty() ? first_memory_ : std::string(name);
        wasm_memory_inst_t memory =
            key.empty() ? nullptr : wasm_runtime_lookup_memory(inst_, key.c_str());
        if (!memory)
            error =
                name.empty() ? "module exports no memory" : "unknown exported memory '" + key + "'";
        return memory;
    }

    char *span(std::string_view name, uint64_t offset, uint64_t length, std::string &error) {
        auto memory = find_memory(name, error);
        if (!memory)
            return nullptr;
        const uint64_t size =
            wasm_memory_get_cur_page_count(memory) * wasm_memory_get_bytes_per_page(memory);
        if (offset > size || length > size - offset) {
            error = "memory access out of bounds";
            return nullptr;
        }
        return static_cast<char *>(wasm_memory_get_base_address(memory));
    }

    bool find_global(std::string_view name, wasm_global_inst_t &global, std::string &error) {
        if (!wasm_runtime_get_export_global_inst(inst_, std::string(name).c_str(), &global)) {
            error = "unknown exported global '" + std::string(name) + "'";
            return false;
        }
        if (!is_number(to_kind(global.kind))) {
            error = "unsupported global type " + std::string(kind_name(to_kind(global.kind)));
            return false;
        }
        return true;
    }

    std::string bytes_;
    wasm_module_t module_ {};
    wasm_module_inst_t inst_ {};
    wasm_exec_env_t env_ {};
    std::vector<Export> exports_;
    std::vector<Import> imports_;
    std::vector<wasm_function_inst_t> functions_; // by export index
    std::deque<ImportSlot> slots_;
    Options options_;
    std::string first_memory_;
    std::atomic<bool> killed_ {false}, deadline_hit_ {false};
};

void Watchdog::run() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        if (entries_.empty()) {
            wake_.wait(lock);
            continue;
        }
        auto soonest = entries_.begin();
        for (auto it = entries_.begin(); it != entries_.end(); ++it)
            if (it->second.deadline < soonest->second.deadline)
                soonest = it;
        if (Clock::now() < soonest->second.deadline) {
            wake_.wait_until(lock, soonest->second.deadline);
            continue;
        }
        // Firing under the lock: `disarm` cannot return while the instance is being terminated.
        soonest->second.instance->fire_deadline();
        entries_.erase(soonest);
    }
}

// ---------------------------------------------------------------------------------------------
// Host import trampoline

void call_import(wasm_exec_env_t env, uint64_t *slots) {
    auto &slot = *static_cast<ImportSlot *>(wasm_runtime_get_function_attachment(env));
    if (slot.raw) {
        slot.raw(env, slots, slot);
        return;
    }
    std::vector<Value> args, results;
    args.reserve(slot.signature.params.size());
    for (size_t i = 0; i < slot.signature.params.size(); ++i)
        args.push_back(from_slot(slot.signature.params[i], slots[i]));
    for (Kind kind : slot.signature.results) {
        Value value;
        value.kind = kind;
        results.push_back(value);
    }
    std::string error;
    bool ok = false;
    try {
        ok = slot.host(args, results, error);
    } catch (const std::exception &e) {
        error = e.what();
    }
    if (!ok) {
        const std::string message =
            slot.module + "." + slot.name + ": " + (error.empty() ? "host import failed" : error);
        wasm_runtime_set_exception(wasm_runtime_get_module_inst(env), message.c_str());
        return;
    }
    if (!slot.signature.results.empty())
        slots[0] = to_slot(convert(results[0], slot.signature.results[0]));
}

// ---------------------------------------------------------------------------------------------
// WASI preview 1 shim: no preopened directories, no args / environment.

constexpr uint32_t WASI_ESUCCESS = 0, WASI_EBADF = 8, WASI_EFAULT = 21, WASI_EINVAL = 28,
                   WASI_ENOSYS = 52;

template <typename T>
T *guest(wasm_exec_env_t env, uint64_t offset, uint64_t count = 1) {
    auto inst = wasm_runtime_get_module_inst(env);
    if (!wasm_runtime_validate_app_addr(inst, offset, sizeof(T) * count))
        return nullptr;
    return static_cast<T *>(wasm_runtime_addr_app_to_native(inst, offset));
}

uint32_t arg32(const uint64_t *slots, int i) {
    return static_cast<uint32_t>(slots[i]);
}

void wasi_return(uint64_t *slots, uint32_t errno_value) {
    slots[0] = errno_value;
}

void wasi_fd_write(wasm_exec_env_t env, uint64_t *slots, ImportSlot &slot) {
    const uint32_t fd = arg32(slots, 0), iovs = arg32(slots, 1), count = arg32(slots, 2),
                   written = arg32(slots, 3);
    if (fd != 1 && fd != 2)
        return wasi_return(slots, WASI_EBADF);
    auto vectors = guest<uint32_t>(env, iovs, uint64_t(count) * 2);
    auto total = guest<uint32_t>(env, written);
    if (!vectors || !total)
        return wasi_return(slots, WASI_EFAULT);
    std::string text;
    for (uint32_t i = 0; i < count; ++i) {
        auto data = guest<char>(env, vectors[i * 2], vectors[i * 2 + 1]);
        if (!data)
            return wasi_return(slots, WASI_EFAULT);
        text.append(data, vectors[i * 2 + 1]);
    }
    if (slot.options->output && !text.empty())
        slot.options->output(static_cast<int>(fd), text);
    *total = static_cast<uint32_t>(text.size());
    wasi_return(slots, WASI_ESUCCESS);
}

void wasi_fd_fdstat_get(wasm_exec_env_t env, uint64_t *slots, ImportSlot &) {
    if (arg32(slots, 0) > 2)
        return wasi_return(slots, WASI_EBADF);
    auto stat = guest<uint8_t>(env, arg32(slots, 1), 24);
    if (!stat)
        return wasi_return(slots, WASI_EFAULT);
    std::memset(stat, 0, 24);
    stat[0] = 2; // character device
    wasi_return(slots, WASI_ESUCCESS);
}

void wasi_sizes_get(wasm_exec_env_t env, uint64_t *slots, ImportSlot &) {
    auto count = guest<uint32_t>(env, arg32(slots, 0));
    auto size = guest<uint32_t>(env, arg32(slots, 1));
    if (!count || !size)
        return wasi_return(slots, WASI_EFAULT);
    *count = 0;
    *size = 0;
    wasi_return(slots, WASI_ESUCCESS);
}

void wasi_clock_time_get(wasm_exec_env_t env, uint64_t *slots, ImportSlot &) {
    const uint32_t clock = arg32(slots, 0);
    auto out = guest<uint8_t>(env, arg32(slots, 2), 8);
    if (!out)
        return wasi_return(slots, WASI_EFAULT);
    using namespace std::chrono;
    uint64_t now;
    if (clock == 0)
        now = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    else if (clock <= 3)
        now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    else
        return wasi_return(slots, WASI_EINVAL);
    std::memcpy(out, &now, sizeof(now));
    wasi_return(slots, WASI_ESUCCESS);
}

void wasi_clock_res_get(wasm_exec_env_t env, uint64_t *slots, ImportSlot &) {
    auto out = guest<uint8_t>(env, arg32(slots, 1), 8);
    if (!out)
        return wasi_return(slots, WASI_EFAULT);
    const uint64_t resolution = 1000;
    std::memcpy(out, &resolution, sizeof(resolution));
    wasi_return(slots, WASI_ESUCCESS);
}

void wasi_random_get(wasm_exec_env_t env, uint64_t *slots, ImportSlot &) {
    const uint32_t length = arg32(slots, 1);
    auto out = guest<uint8_t>(env, arg32(slots, 0), length);
    if (!out)
        return wasi_return(slots, WASI_EFAULT);
    static thread_local std::mt19937_64 engine {std::random_device {}()};
    for (uint32_t i = 0; i < length; ++i)
        out[i] = static_cast<uint8_t>(engine());
    wasi_return(slots, WASI_ESUCCESS);
}

void wasi_proc_exit(wasm_exec_env_t env, uint64_t *slots, ImportSlot &) {
    const std::string message =
        "exit(" + std::to_string(static_cast<int32_t>(arg32(slots, 0))) + ")";
    wasm_runtime_set_exception(wasm_runtime_get_module_inst(env), message.c_str());
}

void wasi_success(wasm_exec_env_t, uint64_t *slots, ImportSlot &) {
    wasi_return(slots, WASI_ESUCCESS);
}
void wasi_badf(wasm_exec_env_t, uint64_t *slots, ImportSlot &) {
    wasi_return(slots, WASI_EBADF);
}
void wasi_nosys(wasm_exec_env_t, uint64_t *slots, ImportSlot &) {
    wasi_return(slots, WASI_ENOSYS);
}

RawHandler wasi_handler(const std::string &name) {
    static const std::map<std::string, RawHandler> handlers {
        {"fd_write", wasi_fd_write},
        {"fd_fdstat_get", wasi_fd_fdstat_get},
        {"args_sizes_get", wasi_sizes_get},
        {"environ_sizes_get", wasi_sizes_get},
        {"args_get", wasi_success},
        {"environ_get", wasi_success},
        {"clock_time_get", wasi_clock_time_get},
        {"clock_res_get", wasi_clock_res_get},
        {"random_get", wasi_random_get},
        {"proc_exit", wasi_proc_exit},
        {"sched_yield", wasi_success},
        {"fd_close", wasi_badf},
        {"fd_seek", wasi_badf},
        {"fd_read", wasi_badf},
        {"fd_prestat_get", wasi_badf},
        {"fd_prestat_dir_name", wasi_badf},
    };
    auto it = handlers.find(name);
    return it == handlers.end() ? wasi_nosys : it->second;
}

bool InstanceImpl::open(std::string bytes, const Resolver &resolver, const Options &options,
                        std::string &error) {
    options_ = options;
    if (!runtime().ready) {
        error = "WAMR initialization failed";
        return false;
    }
    bytes_ = std::move(bytes);
    const bool is_wasm = bytes_.size() >= 4 && bytes_.compare(0, 4, "\0asm", 4) == 0;
    const bool is_aot = bytes_.size() >= 4 && bytes_.compare(0, 4, "\0aot", 4) == 0;

    if (is_aot && GM_WASM_AOT == 0) {
        error = "AOT modules are not supported by this build";
        return false;
    }

    if (bytes_.size() > UINT32_MAX || !(is_wasm || (is_aot && options_.allow_aot))) {
        error = is_aot ? "AOT modules are native code and must be allowed explicitly (trusted "
                         "sources only)"
                       : "invalid Wasm binary";
        return false;
    }

    char message[512] {};
    LoadArgs settings {};
    settings.no_resolve = true;

    module_ = wasm_runtime_load_ex(reinterpret_cast<uint8_t *>(bytes_.data()),
                                   static_cast<uint32_t>(bytes_.size()),
                                   &settings,
                                   message,
                                   sizeof(message));

    if (!module_) {
        error = message;
        return false;
    }

    std::map<std::string, std::vector<NativeSymbol>> symbols;
    const int32_t import_count = wasm_runtime_get_import_count(module_);
    for (int32_t i = 0; i < import_count; ++i) {
        wasm_import_t entry {};
        wasm_runtime_get_import_type(module_, i, &entry);
        const std::string module_name = entry.module_name, name = entry.name;
        if (entry.kind != WASM_IMPORT_EXPORT_KIND_FUNC) {
            error = "import " + module_name + "." + name +
                    " is not a function (only function imports are supported)";
            return false;
        }

        Import import {module_name, name, signature_of(entry.u.func_type)};
        auto &slot = slots_.emplace_back();

        slot.signature = import.signature;
        slot.options = &options_;
        slot.module = module_name;
        slot.name = name;

        if (slot.signature.results.size() > 1) {
            error = "multi-value host import " + module_name + "." + name + " is not supported";
            return false;
        }

        if (resolver)
            slot.host = resolver(import, imports_.size());
        if (!slot.host) {
            if (options_.wasi && module_name == "wasi_snapshot_preview1")
                slot.raw = wasi_handler(name);
            else {
                error = "missing host import " + module_name + "." + name;
                return false;
            }
        }

        imports_.push_back(std::move(import));

        symbols[module_name].push_back(
            {slot.name.c_str(), reinterpret_cast<void *>(call_import), nullptr, &slot});
    }

    {
        std::lock_guard lock(link_mutex());

        bool registered = true;

        for (auto &[group, entries] : symbols)
            registered &= wasm_runtime_register_natives_raw(
                group.c_str(), entries.data(), static_cast<uint32_t>(entries.size()));

        if (registered && wasm_runtime_resolve_symbols(module_))
            inst_ = wasm_runtime_instantiate(
                module_, options_.stack_size, options_.heap_size, message, sizeof(message));

        for (auto &[group, entries] : symbols)
            wasm_runtime_unregister_natives(group.c_str(), entries.data());
    }

    if (!inst_) {
        error = *message ? message : "failed to link Wasm imports";
        return false;
    }

    env_ = wasm_runtime_create_exec_env(inst_, options_.stack_size);
    if (!env_) {
        error = "failed to allocate the Wasm stack";
        return false;
    }

    const int32_t export_count = wasm_runtime_get_export_count(module_);

    for (int32_t i = 0; i < export_count; ++i) {
        wasm_export_t entry {};

        wasm_runtime_get_export_type(module_, i, &entry);
        Export item;

        item.name = entry.name;
        item.type = entry.kind == WASM_IMPORT_EXPORT_KIND_FUNC     ? Export::Type::function
                    : entry.kind == WASM_IMPORT_EXPORT_KIND_TABLE  ? Export::Type::table
                    : entry.kind == WASM_IMPORT_EXPORT_KIND_MEMORY ? Export::Type::memory
                                                                   : Export::Type::global;

        wasm_function_inst_t function {};

        if (item.type == Export::Type::function) {
            item.signature = signature_of(entry.u.func_type);
            function = wasm_runtime_lookup_function(inst_, entry.name);
        } else if (item.type == Export::Type::memory && first_memory_.empty())
            first_memory_ = item.name;

        exports_.push_back(std::move(item));
        functions_.push_back(function);
    }

    return true;
}

bool InstanceImpl::call(int index, const std::vector<Value> &args, std::vector<Value> &results,
                        Duration deadline, std::string &error) {
    results.clear();

    if (index < 0 || static_cast<size_t>(index) >= functions_.size() || !functions_[index]) {
        error = "export is not a function";
        return false;
    }

    if (killed_) {
        error = "terminated";
        return false;
    }

    const Signature &signature = exports_[index].signature;
    if (args.size() != signature.params.size()) {
        error = "'" + exports_[index].name + "' expects " +
                std::to_string(signature.params.size()) + " arguments, got " +
                std::to_string(args.size());
        return false;
    }

    std::vector<wasm_val_t> in, out(signature.results.size());

    for (size_t i = 0; i < args.size(); ++i) {
        if (!is_number(signature.params[i])) {
            error = "parameter type " + std::string(kind_name(signature.params[i])) +
                    " cannot be passed from Lua";
            return false;
        }

        in.push_back(to_wasm(convert(args[i], signature.params[i])));
    }

    for (Kind kind : signature.results)
        if (!is_number(kind)) {
            error = "result type " + std::string(kind_name(kind)) + " cannot be returned to Lua";
            return false;
        }

    wasm_runtime_clear_exception(inst_);
    deadline_hit_ = false;

    if (killed_) // terminate() raced the clear above
        wasm_runtime_terminate(inst_);

    uint64_t token = 0;
    if (deadline.count() > 0)
        token = watchdog().arm(this, Watchdog::Clock::now() + deadline);

    const bool ok = wasm_runtime_call_wasm_a(env_,
                                             functions_[index],
                                             static_cast<uint32_t>(out.size()),
                                             out.data(),
                                             static_cast<uint32_t>(in.size()),
                                             in.data());

    if (token)
        watchdog().disarm(token);

    if (!ok) {
        if (deadline_hit_)
            error = "deadline exceeded (" + std::to_string(deadline.count()) + " ms)";
        else if (killed_)
            error = "terminated";
        else
            error = clean_exception(wasm_runtime_get_exception(inst_));

        wasm_runtime_clear_exception(inst_);
        return false;
    }

    // A deadline that fired after the guest returned must not poison the next call.
    wasm_runtime_clear_exception(inst_);
    for (const auto &v : out)
        results.push_back(from_wasm(v));

    return true;
}

} // namespace

Value convert(const Value &value, Kind kind) {
    if (value.kind == kind)
        return value;

    switch (kind) {
    case Kind::i32: {
        if (value.kind == Kind::i64)
            return Value::i32(static_cast<int32_t>(static_cast<uint32_t>(value.of.i64)));
        // JavaScript ToInt32: truncate, wrap modulo 2^32, non-finite -> 0.
        const double number = as_double(value);
        double bits = std::isfinite(number) ? std::fmod(std::trunc(number), 4294967296.0) : 0;
        if (bits < 0)
            bits += 4294967296.0;
        return Value::i32(static_cast<int32_t>(static_cast<uint32_t>(bits)));
    }
    case Kind::i64: {
        if (value.kind == Kind::i32)
            return Value::i64(value.of.i32);
        const double number = std::trunc(as_double(value));
        if (number != number)
            return Value::i64(0);
        if (number >= 9223372036854775807.0)
            return Value::i64(std::numeric_limits<int64_t>::max());
        if (number <= -9223372036854775808.0)
            return Value::i64(std::numeric_limits<int64_t>::min());
        return Value::i64(static_cast<int64_t>(number));
    }
    case Kind::f32:
        return Value::f32(static_cast<float>(as_double(value)));
    default:
        return Value::f64(as_double(value));
    }
}

std::unique_ptr<Instance> Instance::load(std::string bytes, const Resolver &resolver,
                                         const Options &options, std::string &error) {
    auto instance = std::make_unique<InstanceImpl>();
    if (!instance->open(std::move(bytes), resolver, options, error))
        return nullptr;

    return instance;
}

Features features() {
    Features result {};
    result.mode = "fast-interp";
    result.aot = GM_WASM_AOT != 0;
    result.simd = GM_WASM_SIMD != 0;
    result.tail_calls = GM_WASM_TAIL_CALL != 0;
    result.wasi = true;
    return result;
}

void shutdown() {
    watchdog().stop();
}

} // namespace gmwasm
