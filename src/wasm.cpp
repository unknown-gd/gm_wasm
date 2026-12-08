// Lua binding of the core (`wasm` global). Instances live behind integer ids, each owns a worker
// thread for asynchronous operations; `call` / `run` execute synchronously on the calling (main)
// thread when the instance is idle. See README.md for the protocol.
#include "engine.hpp"
#include "lua.hpp"

#include <atomic>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <thread>
#include <vector>

#ifdef _WIN32
#define EXPORT extern "C" __declspec(dllexport)
#else
#define EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {
using Json = nlohmann::json;
using gmwasm::Instance;
using gmwasm::Kind;
using gmwasm::Value;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------------------------
// Messages for `poll`

struct Message {
    enum class Type { load, reply, import, output } type;
    int id = 0;
    int request = 0;
    bool ok = true;
    bool has_text = false; // reply carries `text` (data or error) instead of `values`
    std::string text;
    std::vector<Value> values;
    uint64_t token = 0;
    size_t index = 0;
    int fd = 0;
};

std::mutex messages_mutex;
std::deque<Message> messages;

void emit(Message message) {
    std::lock_guard lock(messages_mutex);
    messages.push_back(std::move(message));
}

// ---------------------------------------------------------------------------------------------
// Lua values <-> Wasm values. i64 travels as a decimal string (Lua numbers are doubles).

bool parse_i64(std::string_view text, int64_t &out) {
    if (text.empty())
        return false;
    bool negative = text[0] == '-';
    size_t i = negative || text[0] == '+' ? 1 : 0;
    if (i == text.size())
        return false;
    uint64_t value = 0;
    for (; i < text.size(); ++i) {
        if (text[i] < '0' || text[i] > '9')
            return false;
        const uint64_t digit = static_cast<uint64_t>(text[i] - '0');
        if (value > (UINT64_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    // Unsigned values above INT64_MAX wrap, the way BigInt.asIntN(64) does.
    out = static_cast<int64_t>(negative ? 0 - value : value);
    return true;
}

bool to_value(const LuaState &lua, int index, Value &value, std::string &error) {
    switch (lua.type(index)) {
    case LUA_TNUMBER:
        value = Value::f64(lua.to_number(index));
        return true;
    case LUA_TBOOLEAN:
        value = Value::i32(lua.to_boolean(index) ? 1 : 0);
        return true;
    case LUA_TNIL:
    case -1: // none
        value = Value::i32(0);
        return true;
    case LUA_TSTRING: {
        int64_t parsed = 0;
        if (parse_i64(lua.get_string(index), parsed)) {
            value = Value::i64(parsed);
            return true;
        }
        error = "expected a decimal i64 string, got '" + std::string(lua.get_string(index)) + "'";
        return false;
    }
    default:
        error = "Wasm values must be numbers, i64 decimal strings, booleans or nil";
        return false;
    }
}

void push_value(const LuaState &lua, const Value &value) {
    switch (value.kind) {
    case Kind::i32:
        lua.push_number(value.of.i32);
        break;
    case Kind::i64:
        lua.push_string(std::to_string(value.of.i64));
        break;
    case Kind::f32:
        lua.push_number(value.of.f32);
        break;
    default:
        lua.push_number(value.of.f64);
        break;
    }
}

// ---------------------------------------------------------------------------------------------
// Operations shared by the synchronous (`call`, `run`) and asynchronous (`submit`) paths.

struct Operation {
    enum class Type { call, read, write, size, grow, get, set } type;
    int function = -1;
    std::chrono::milliseconds deadline {0};
    std::vector<Value> args;
    std::string memory, data;
    uint64_t offset = 0, length = 0;
    uint32_t pages = 0;
};

struct Result {
    bool ok = true;
    bool has_text = false;
    std::string text;
    std::vector<Value> values;
};

std::string optional_string(const LuaState &lua, int index) {
    return lua.type(index) == LUA_TSTRING ? std::string(lua.get_string(index)) : std::string();
}

uint64_t to_offset(double number) { return number > 0 ? static_cast<uint64_t>(number) : 0; }

// Reads `function_index, deadline_ms, ...args` starting at `index`.
bool parse_call(const LuaState &lua, int index, Operation &op, std::string &error) {
    op.type = Operation::Type::call;
    op.function = static_cast<int>(lua.to_number(index));
    op.deadline = std::chrono::milliseconds(static_cast<int64_t>(lua.to_number(index + 1)));
    const int top = lua.top();
    for (int i = index + 2; i <= top; ++i) {
        Value value;
        if (!to_value(lua, i, value, error))
            return false;
        op.args.push_back(value);
    }
    return true;
}

// Reads `op, ...` starting at `index`.
bool parse_operation(const LuaState &lua, int index, Operation &op, std::string &error) {
    const std::string_view name = lua.get_string(index);
    if (name == "call")
        return parse_call(lua, index + 1, op, error);
    if (name == "read") {
        op.type = Operation::Type::read;
        op.memory = optional_string(lua, index + 1);
        op.offset = to_offset(lua.to_number(index + 2));
        op.length = to_offset(lua.to_number(index + 3));
    } else if (name == "write") {
        op.type = Operation::Type::write;
        op.memory = optional_string(lua, index + 1);
        op.offset = to_offset(lua.to_number(index + 2));
        op.data = std::string(lua.get_string(index + 3));
    } else if (name == "size") {
        op.type = Operation::Type::size;
        op.memory = optional_string(lua, index + 1);
    } else if (name == "grow") {
        op.type = Operation::Type::grow;
        op.memory = optional_string(lua, index + 1);
        op.pages = static_cast<uint32_t>(to_offset(lua.to_number(index + 2)));
    } else if (name == "get" || name == "set") {
        op.type = name == "get" ? Operation::Type::get : Operation::Type::set;
        op.memory = optional_string(lua, index + 1); // global name
        if (op.type == Operation::Type::set) {
            Value value;
            if (!to_value(lua, index + 2, value, error))
                return false;
            op.args.push_back(value);
        }
    } else {
        error = "unknown Wasm operation '" + std::string(name) + "'";
        return false;
    }
    return true;
}

Result execute(Instance &instance, const Operation &op) {
    Result result;
    std::string &error = result.text;
    switch (op.type) {
    case Operation::Type::call:
        result.ok = instance.call(op.function, op.args, result.values, op.deadline, error);
        break;
    case Operation::Type::read:
        result.ok = instance.read(op.memory, op.offset, op.length, result.text, error);
        result.has_text = true;
        break;
    case Operation::Type::write:
        result.ok = instance.write(op.memory, op.offset, op.data, error);
        break;
    case Operation::Type::size: {
        uint64_t bytes = 0;
        result.ok = instance.memory_size(op.memory, bytes, error);
        result.values.push_back(Value::f64(static_cast<double>(bytes)));
        break;
    }
    case Operation::Type::grow: {
        uint64_t previous = 0;
        result.ok = instance.grow(op.memory, op.pages, previous, error);
        result.values.push_back(Value::f64(static_cast<double>(previous)));
        break;
    }
    case Operation::Type::get: {
        Value value;
        result.ok = instance.get_global(op.memory, value, error);
        result.values.push_back(value);
        break;
    }
    case Operation::Type::set:
        result.ok = instance.set_global(op.memory, op.args[0], error);
        break;
    }
    if (!result.ok) {
        result.has_text = true;
        result.values.clear();
    }
    return result;
}

// ---------------------------------------------------------------------------------------------
// Instances

// Set while the main thread runs guest code synchronously: Lua imports call straight into Lua.
thread_local lua_State *current_lua = nullptr;
int dispatcher_ref = -2; // LUA_NOREF

struct Pending {
    std::mutex mutex;
    std::condition_variable wake;
    bool done = false, ok = false;
    Value value;
    std::string error;
};

std::mutex pending_mutex;
std::map<uint64_t, std::shared_ptr<Pending>> pending_imports;
uint64_t next_token = 0;

struct Slot {
    int id = 0;
    std::unique_ptr<Instance> instance;  // owned by whoever holds `exec`
    std::atomic<Instance *> ready {nullptr}; // published once loaded
    std::mutex exec;
    std::mutex queue_mutex;
    std::condition_variable queue_wake;
    std::deque<std::function<Message()>> queue;
    std::atomic<int> outstanding {0}; // queued + running async tasks
    std::atomic<bool> closing {false};
    // Thread running a synchronous operation: its Lua imports may touch memory / globals again.
    std::atomic<std::thread::id> owner {};
    // The worker waits inside a host import for Lua: the guest is suspended, the main thread may
    // read and write memory / globals meanwhile (no calls).
    std::atomic<bool> parked {false};
    std::thread worker;

    void start() {
        worker = std::thread([this] {
            for (;;) {
                std::function<Message()> task;
                {
                    std::unique_lock lock(queue_mutex);
                    queue_wake.wait(lock, [this] { return closing || !queue.empty(); });
                    if (closing)
                        return;
                    task = std::move(queue.front());
                    queue.pop_front();
                }
                Message message = task();
                --outstanding; // before the reply: its continuation may run `call` right away
                emit(std::move(message));
            }
        });
    }

    void post(std::function<Message()> task) {
        ++outstanding;
        {
            std::lock_guard lock(queue_mutex);
            queue.push_back(std::move(task));
        }
        queue_wake.notify_one();
    }

    // Main thread only. Terminates the running call, waits for the worker to leave.
    void close() {
        if (closing.exchange(true))
            return;
        if (Instance *loaded = ready.load())
            loaded->terminate();
        queue_wake.notify_one();
        if (worker.joinable())
            worker.join();
    }

    ~Slot() { close(); }
};

std::map<int, std::shared_ptr<Slot>> slots;
int next_id = 0;

std::shared_ptr<Slot> find_slot(int id) {
    auto it = slots.find(id);
    return it == slots.end() ? nullptr : it->second;
}

// Calls the Lua dispatcher `( id, import_index, ...args ) -> result` on the main thread.
bool dispatch_on_main(lua_State *L, int id, size_t index, const std::vector<Value> &args, std::vector<Value> &results,
                      std::string &error) {
    LuaState lua(L);
    const int top = lua.top();
    if (!lua.check_stack(static_cast<int>(args.size()) + 4)) {
        error = "Lua stack overflow";
        return false;
    }
    lua.push_ref(dispatcher_ref);
    if (lua.type(-1) != LUA_TFUNCTION) {
        lua.set_top(top);
        error = "no Lua import dispatcher";
        return false;
    }
    lua.push_number(id);
    lua.push_number(static_cast<double>(index));
    for (const auto &value : args)
        push_value(lua, value);
    if (!lua.pcall(static_cast<int>(args.size()) + 2, 1)) {
        error = std::string(lua.get_string(-1));
        lua.set_top(top);
        return false;
    }
    bool ok = true;
    if (!results.empty())
        ok = to_value(lua, -1, results[0], error);
    lua.set_top(top);
    return ok;
}

gmwasm::HostFunction lua_import(Slot *slot, size_t index) {
    return [slot, index](const std::vector<Value> &args, std::vector<Value> &results, std::string &error) {
        if (current_lua)
            return dispatch_on_main(current_lua, slot->id, index, args, results, error);

        Message message {Message::Type::import};
        message.id = slot->id;
        message.index = index;
        message.values = args;
        if (results.empty()) { // nothing to wait for: notify Lua and continue
            emit(std::move(message));
            return true;
        }

        // Block the worker until Lua resolves the import from `poll`.
        auto pending = std::make_shared<Pending>();
        {
            std::lock_guard lock(pending_mutex);
            message.token = ++next_token;
            pending_imports[message.token] = pending;
        }
        const uint64_t token = message.token;
        slot->parked = true;
        emit(std::move(message));
        struct Unpark {
            Slot *slot;
            ~Unpark() { slot->parked = false; }
        } unpark {slot};
        std::unique_lock lock(pending->mutex);
        while (!pending->done) {
            Instance *loaded = slot->ready.load();
            if (slot->closing || (loaded && loaded->interrupted())) {
                lock.unlock();
                std::lock_guard guard(pending_mutex);
                pending_imports.erase(token);
                error = "interrupted while waiting for Lua";
                return false;
            }
            pending->wake.wait_for(lock, 5ms);
        }
        if (!pending->ok) {
            error = pending->error;
            return false;
        }
        results[0] = pending->value;
        return true;
    };
}

void describe(const gmwasm::Signature &signature, Json &item) {
    Json params = Json::array(), results = Json::array();
    for (Kind kind : signature.params)
        params.push_back(gmwasm::kind_name(kind));
    for (Kind kind : signature.results)
        results.push_back(gmwasm::kind_name(kind));
    item["params"] = std::move(params);
    item["results"] = std::move(results);
}

std::string describe(const Instance &instance) {
    static const char *kinds[] = {"function", "table", "memory", "global"};
    Json exports = Json::array(), imports = Json::array();
    for (const auto &entry : instance.exports()) {
        Json item {{"name", entry.name}, {"kind", kinds[static_cast<int>(entry.type)]}};
        if (entry.type == gmwasm::Export::Type::function)
            describe(entry.signature, item);
        exports.push_back(std::move(item));
    }
    for (const auto &entry : instance.imports()) {
        Json item {{"module", entry.module}, {"name", entry.name}};
        describe(entry.signature, item);
        imports.push_back(std::move(item));
    }
    return Json {{"exports", exports}, {"imports", imports}}.dump();
}

// ---------------------------------------------------------------------------------------------
// Lua functions

int l_features(lua_State *L) {
    LuaState lua(L);
    const auto features = gmwasm::features();
    lua.new_table(8);
    lua.push_string(features.mode);
    lua.set_field(-2, "mode");
    lua.push_boolean(features.aot);
    lua.set_field(-2, "aot");
    lua.push_boolean(features.simd);
    lua.set_field(-2, "simd");
    lua.push_boolean(features.wasi);
    lua.set_field(-2, "wasi");
    lua.push_boolean(features.tail_calls);
    lua.set_field(-2, "tail_calls");
    lua.push_boolean(features.exceptions);
    lua.set_field(-2, "exceptions");
    lua.push_boolean(true);
    lua.set_field(-2, "sync");
    return 1;
}

// load( bytes, imports_json, options_json ) -> id
// imports_json: { module = { name = "lua" | <number> } }; completion arrives through `poll`.
int l_load(lua_State *L) {
    LuaState lua(L);
    std::string bytes(lua.get_string(1));
    Json spec, options;
    try {
        spec = lua.type(2) == LUA_TSTRING ? Json::parse(lua.get_string(2)) : Json::object();
        options = lua.type(3) == LUA_TSTRING ? Json::parse(lua.get_string(3)) : Json::object();
    } catch (const std::exception &e) {
        lua.error(std::string("invalid Wasm load arguments: ") + e.what());
    }

    auto slot = std::make_shared<Slot>();
    slot->id = ++next_id;
    slots[slot->id] = slot;
    slot->start();

    gmwasm::Options settings;
    settings.allow_aot = options.value("allow_aot", false);
    settings.wasi = options.value("wasi", true);
    settings.stack_size = options.value("stack_size", settings.stack_size);
    const int id = slot->id;
    settings.output = [id](int fd, std::string_view text) {
        Message message {Message::Type::output};
        message.id = id;
        message.fd = fd;
        message.text = std::string(text);
        emit(std::move(message));
    };

    Slot *raw = slot.get();
    slot->post([raw, bytes = std::move(bytes), spec = std::move(spec), settings]() mutable {
        gmwasm::Resolver resolver = [raw, &spec](const gmwasm::Import &import, size_t index) -> gmwasm::HostFunction {
            auto group = spec.find(import.module);
            if (group == spec.end() || !group->is_object())
                return {};
            auto binding = group->find(import.name);
            if (binding == group->end())
                return {};
            if (binding->is_number()) {
                const double constant = binding->get<double>();
                return [constant](const std::vector<Value> &, std::vector<Value> &results, std::string &) {
                    if (!results.empty())
                        results[0] = Value::f64(constant);
                    return true;
                };
            }
            return lua_import(raw, index);
        };
        Message message {Message::Type::load};
        message.id = raw->id;
        std::lock_guard lock(raw->exec);
        std::string error;
        raw->instance = Instance::load(std::move(bytes), resolver, settings, error);
        if (!raw->instance) {
            message.ok = false;
            message.text = error;
        } else {
            message.text = describe(*raw->instance);
            raw->ready = raw->instance.get();
        }
        return message;
    });

    lua.push_number(id);
    return 1;
}

// Pushes `true, ...values` / `true, text` or `false, error`.
int push_result(const LuaState &lua, const Result &result) {
    lua.check_stack(static_cast<int>(result.values.size()) + 2);
    lua.push_boolean(result.ok);
    if (result.has_text) {
        lua.push_string(result.text);
        return 2;
    }
    for (const auto &value : result.values)
        push_value(lua, value);
    return 1 + static_cast<int>(result.values.size());
}

// Runs `op` on the calling thread; returns nothing when the instance is busy or still loading
// (the caller then uses `submit`), `false, error` when closed.
using Parser = bool (*)(const LuaState &lua, int index, Operation &op, std::string &error);

int run_sync(lua_State *L, Parser parse, int op_index) {
    LuaState lua(L);
    auto slot = find_slot(static_cast<int>(lua.to_number(1)));
    if (!slot || slot->closing) {
        lua.push_boolean(false);
        lua.push_string("WebAssembly instance is closed");
        return 2;
    }
    Instance *instance = slot->ready.load();
    if (!instance)
        return 0;

    Operation op;
    std::string error;
    if (!parse(lua, op_index, op, error)) {
        lua.push_boolean(false);
        lua.push_string(error);
        return 2;
    }

    // Inside a Lua import of this instance: the guest is suspended in the host call.
    if (slot->owner.load() == std::this_thread::get_id() || slot->parked) {
        if (op.type == Operation::Type::call) {
            lua.push_boolean(false);
            lua.push_string("re-entrant call into a running WebAssembly instance (memory and globals are allowed)");
            return 2;
        }
        return push_result(lua, execute(*instance, op));
    }

    if (slot->outstanding > 0)
        return 0;
    std::unique_lock lock(slot->exec, std::try_to_lock);
    if (!lock.owns_lock())
        return 0;

    slot->owner = std::this_thread::get_id();
    lua_State *previous = current_lua;
    current_lua = L;
    Result result = execute(*instance, op);
    current_lua = previous;
    slot->owner = std::thread::id {};
    return push_result(lua, result);
}

// call( id, function_index, deadline_ms, ...args ) -> true, ...results | false, error | (busy)
int l_call(lua_State *L) { return run_sync(L, parse_call, 2); }

// busy( id ) -> true while loading or while worker-thread operations are queued / running:
// `call` / `run` would return nothing then, use `submit` to keep the order.
int l_busy(lua_State *L) {
    LuaState lua(L);
    auto slot = find_slot(static_cast<int>(lua.to_number(1)));
    lua.push_boolean(slot && !slot->closing && (!slot->ready.load() || (slot->outstanding > 0 && !slot->parked)));
    return 1;
}

// run( id, op, ... ) -> true, ... | false, error | (busy)
int l_run(lua_State *L) { return run_sync(L, parse_operation, 2); }

// submit( id, request, op, ... ): the reply arrives through `poll`.
int l_submit(lua_State *L) {
    LuaState lua(L);
    auto slot = find_slot(static_cast<int>(lua.to_number(1)));
    const int request = static_cast<int>(lua.to_number(2));
    Operation op;
    std::string error;
    if (!slot || slot->closing)
        error = "WebAssembly instance is closed";
    else
        parse_operation(lua, 3, op, error);
    if (!error.empty()) {
        Message message {Message::Type::reply};
        message.id = static_cast<int>(lua.to_number(1));
        message.request = request;
        message.ok = false;
        message.has_text = true;
        message.text = error;
        emit(std::move(message));
        return 0;
    }
    Slot *raw = slot.get();
    slot->post([raw, request, op = std::move(op)] {
        Message message {Message::Type::reply};
        message.id = raw->id;
        message.request = request;
        std::lock_guard lock(raw->exec);
        if (!raw->instance) {
            message.ok = false;
            message.has_text = true;
            message.text = "WebAssembly module failed to load";
        } else {
            Result result = execute(*raw->instance, op);
            message.ok = result.ok;
            message.has_text = result.has_text;
            message.text = std::move(result.text);
            message.values = std::move(result.values);
        }
        return message;
    });
    return 0;
}

// poll() -> "load", id, ok, info | error
//         | "reply", id, request, ok, ...values | text
//         | "import", id, token, import_index, ...args   (token 0: nothing to resolve)
//         | "output", id, fd, text
int l_poll(lua_State *L) {
    Message message;
    {
        std::lock_guard lock(messages_mutex);
        if (messages.empty())
            return 0;
        message = std::move(messages.front());
        messages.pop_front();
    }
    LuaState lua(L);
    lua.check_stack(static_cast<int>(message.values.size()) + 6);
    switch (message.type) {
    case Message::Type::load:
        lua.push_string("load");
        lua.push_number(message.id);
        lua.push_boolean(message.ok);
        lua.push_string(message.text);
        return 4;
    case Message::Type::reply: {
        lua.push_string("reply");
        lua.push_number(message.id);
        lua.push_number(message.request);
        Result result;
        result.ok = message.ok;
        result.has_text = message.has_text;
        result.text = std::move(message.text);
        result.values = std::move(message.values);
        return 3 + push_result(lua, result);
    }
    case Message::Type::import:
        lua.push_string("import");
        lua.push_number(message.id);
        lua.push_number(static_cast<double>(message.token));
        lua.push_number(static_cast<double>(message.index));
        for (const auto &value : message.values)
            push_value(lua, value);
        return 4 + static_cast<int>(message.values.size());
    default:
        lua.push_string("output");
        lua.push_number(message.id);
        lua.push_number(message.fd);
        lua.push_string(message.text);
        return 4;
    }
}

// resolve( token, ok, value | error )
int l_resolve(lua_State *L) {
    LuaState lua(L);
    std::shared_ptr<Pending> pending;
    {
        std::lock_guard lock(pending_mutex);
        auto it = pending_imports.find(static_cast<uint64_t>(lua.to_number(1)));
        if (it == pending_imports.end())
            return 0;
        pending = it->second;
        pending_imports.erase(it);
    }
    std::lock_guard lock(pending->mutex);
    pending->ok = lua.to_boolean(2);
    if (pending->ok)
        pending->ok = to_value(lua, 3, pending->value, pending->error);
    else
        pending->error = std::string(lua.get_string(3));
    pending->done = true;
    pending->wake.notify_one();
    return 0;
}

int l_close(lua_State *L) {
    LuaState lua(L);
    auto it = slots.find(static_cast<int>(lua.to_number(1)));
    if (it == slots.end())
        return 0;
    auto slot = it->second;
    slots.erase(it);
    slot->close();
    return 0;
}

// dispatcher( fn ): fn( id, import_index, ...args ) -> result, used during synchronous calls.
int l_dispatcher(lua_State *L) {
    LuaState lua(L);
    if (dispatcher_ref >= 0)
        lua.unref(dispatcher_ref);
    lua.set_top(1);
    dispatcher_ref = lua.ref();
    return 0;
}

void close_all() {
    for (auto &[id, slot] : slots)
        slot->close();
    slots.clear();
    std::lock_guard lock(pending_mutex);
    pending_imports.clear();
}

} // namespace

EXPORT int gmod13_open(lua_State *L) {
    if (!lua_api().load())
        return 0;
    LuaState lua(L);
    lua.new_table(12);
    const std::pair<const char *, lua_CFunction> functions[] = {
        {"features", l_features}, {"load", l_load},       {"call", l_call},
        {"run", l_run},           {"submit", l_submit},   {"poll", l_poll},
        {"resolve", l_resolve},   {"close", l_close},     {"dispatcher", l_dispatcher},
        {"busy", l_busy},
    };
    for (const auto &[name, function] : functions) {
        lua.push_function(function);
        lua.set_field(-2, name);
    }
    lua.push_number(2);
    lua.set_field(-2, "version");
    lua.push_value(-1);
    lua.set_field(LUA_GLOBALSINDEX, "wasm");
    return 1;
}

EXPORT int gmod13_close(lua_State *L) {
    close_all();
    gmwasm::shutdown();
    {
        std::lock_guard lock(messages_mutex);
        messages.clear();
    }
    if (dispatcher_ref >= 0)
        LuaState(L).unref(dispatcher_ref);
    dispatcher_ref = -2;
    // The Lua API stays bound: finalizers running after this (`close` from `__gc`) must not call
    // through null pointers, and lua_shared outlives the module anyway.
    return 0;
}
