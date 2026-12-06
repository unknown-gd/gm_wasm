#include "lua.hpp"
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <thread>
#include <vector>
#include <wasm_export.h>

#ifdef _WIN32
#define EXPORT extern "C" __declspec(dllexport)
#else
#define EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {
using Json = nlohmann::json;
using Error = std::runtime_error;
struct Packet {
    std::string header, bytes;
};
std::mutex mutex;
std::condition_variable wake;
std::deque<Packet> requests, replies;
std::thread worker;
bool stopping = false;

void emit(Json header, std::string bytes = {}) {
    Packet packet {header.dump(), std::move(bytes)};
    std::lock_guard lock(mutex);
    replies.push_back(std::move(packet));
}

const char *type_name(wasm_valkind_t kind) {
    switch (kind) {
    case WASM_I32:
        return "i32";
    case WASM_I64:
        return "i64";
    case WASM_F32:
        return "f32";
    case WASM_F64:
        return "f64";
    case WASM_V128:
        return "v128";
    case WASM_FUNCREF:
        return "funcref";
    default:
        return "externref";
    }
}

Json encode(wasm_val_t v) {
    if (v.kind == WASM_I64)
        return {{"i64", std::to_string(v.of.i64)}};
    if (v.kind == WASM_I32)
        return v.of.i32;
    if (v.kind != WASM_F32 && v.kind != WASM_F64)
        throw Error("unsupported Wasm value type");
    double n = v.kind == WASM_F32 ? v.of.f32 : v.of.f64;
    if (std::isnan(n))
        return {{"f", "NaN"}};
    if (std::isinf(n))
        return {{"f", n < 0 ? "-Infinity" : "Infinity"}};
    if (n == 0 && std::signbit(n))
        return {{"f", "-0"}};
    return n;
}

wasm_val_t decode(wasm_valkind_t kind, const Json &value) {
    wasm_val_t v {};
    v.kind = kind;
    if (kind == WASM_I64) {
        const auto text = value.is_string() ? value.get<std::string>() : value.dump();
        size_t used = 0;
        v.of.i64 = std::stoll(text, &used);
        if (used != text.size())
            throw Error("expected an i64 integer");
        return v;
    }
    double number = 0;
    if (value.is_number())
        number = value.get<double>();
    else if (value.is_string())
        number = std::stod(value.get<std::string>());
    else if (value.is_boolean())
        number = value.get<bool>() ? 1 : 0;
    else if (!value.is_null())
        throw Error("expected a numeric Wasm argument");

    if (kind == WASM_I32) {
        double bits = std::isfinite(number) ? std::fmod(std::trunc(number), 4294967296.0) : 0;
        if (bits < 0)
            bits += 4294967296.0;
        v.of.i32 = static_cast<int32_t>(static_cast<uint32_t>(bits));
    } else if (kind == WASM_F32)
        v.of.f32 = static_cast<float>(number);
    else if (kind == WASM_F64)
        v.of.f64 = number;
    else
        throw Error("unsupported Wasm value type");
    return v;
}

struct Import {
    int id;
    std::string group, name;
    bool notify;
    wasm_func_type_t type {};
    uint64_t result_bits {};
};

void imported(wasm_exec_env_t env, uint64_t *slots) {
    auto &fn = *static_cast<Import *>(wasm_runtime_get_function_attachment(env));
    try {
        if (fn.notify) {
            Json args = Json::array();
            for (unsigned i = 0; i < wasm_func_type_get_param_count(fn.type); ++i) {
                wasm_val_t v {};
                v.kind = wasm_func_type_get_param_valkind(fn.type, i);
                std::memcpy(&v.of, slots + i, sizeof(uint64_t));
                args.push_back(encode(v));
            }
            emit({{"id", fn.id},
                  {"event", "import"},
                  {"group", fn.group},
                  {"name", fn.name},
                  {"args", args}});
        }
        if (wasm_func_type_get_result_count(fn.type))
            slots[0] = fn.result_bits;
    } catch (const std::exception &e) {
        wasm_runtime_set_exception(wasm_runtime_get_module_inst(env), e.what());
    }
}

struct Instance {
    std::string bytes;
    wasm_module_t module {};
    wasm_module_inst_t inst {};
    wasm_exec_env_t env {};
    std::map<std::string, wasm_func_type_t> functions;
    std::deque<Import> imports;
    std::map<std::string, std::vector<NativeSymbol>> symbols;
    std::string first_memory;
    ~Instance() {
        if (env)
            wasm_runtime_destroy_exec_env(env);
        if (inst)
            wasm_runtime_deinstantiate(inst);
        if (module)
            wasm_runtime_unload(module);
    }

    Json load(int id, std::string binary, const Json &bindings) {
        bytes = std::move(binary);
        if (bytes.size() > UINT32_MAX || bytes.compare(0, 4, "\0asm", 4) != 0)
            throw Error("invalid Wasm binary");
        char error[512] {};
        LoadArgs settings {};
        settings.no_resolve = true;
        module = wasm_runtime_load_ex(reinterpret_cast<uint8_t *>(bytes.data()),
                                      bytes.size(),
                                      &settings,
                                      error,
                                      sizeof(error));
        if (!module)
            throw Error(error);
        for (int i = 0; i < wasm_runtime_get_import_count(module); ++i) {
            wasm_import_t entry {};
            wasm_runtime_get_import_type(module, i, &entry);
            if (entry.kind != WASM_IMPORT_EXPORT_KIND_FUNC ||
                !bindings.contains(entry.module_name) ||
                !bindings.at(entry.module_name).contains(entry.name))
                throw Error(std::string("missing host import ") + entry.module_name + "." +
                            entry.name);
            const auto &binding = bindings.at(entry.module_name).at(entry.name);
            auto &fn = imports.emplace_back(Import {
                id, entry.module_name, entry.name, binding.is_boolean(), entry.u.func_type});
            if (wasm_func_type_get_result_count(fn.type) > 1)
                throw Error("multi-value host imports unsupported");
            if (!fn.notify && wasm_func_type_get_result_count(fn.type)) {
                auto result = decode(wasm_func_type_get_result_valkind(fn.type, 0), binding);
                std::memcpy(&fn.result_bits, &result.of, sizeof(fn.result_bits));
            }
            symbols[fn.group].push_back(
                {fn.name.c_str(), reinterpret_cast<void *>(imported), nullptr, &fn});
        }
        // Registrations only serve this link. The resolved attachments live with the instance.
        bool registered = true;
        for (auto &[group, syms] : symbols)
            registered &=
                wasm_runtime_register_natives_raw(group.c_str(), syms.data(), syms.size());
        wasm_runtime_resolve_symbols(module);
        if (registered)
            inst = wasm_runtime_instantiate(module, 128 * 1024, 0, error, sizeof(error));
        for (auto &[group, syms] : symbols)
            wasm_runtime_unregister_natives(group.c_str(), syms.data());
        if (!inst)
            throw Error(*error ? error : "failed to link Wasm imports");
        env = wasm_runtime_create_exec_env(inst, 128 * 1024);
        if (!env)
            throw Error("failed to allocate Wasm stack");
        Json exports = Json::array();
        for (int i = 0; i < wasm_runtime_get_export_count(module); ++i) {
            wasm_export_t e {};
            wasm_runtime_get_export_type(module, i, &e);
            static const char *names[] = {"function", "table", "memory", "global"};
            Json item {{"name", e.name}, {"kind", names[e.kind]}};
            if (e.kind == WASM_IMPORT_EXPORT_KIND_MEMORY && first_memory.empty())
                first_memory = e.name;
            if (e.kind == WASM_IMPORT_EXPORT_KIND_FUNC) {
                auto t = functions[e.name] = e.u.func_type;
                Json params = Json::array(), results = Json::array();
                for (unsigned j = 0; j < wasm_func_type_get_param_count(t); ++j)
                    params.push_back(type_name(wasm_func_type_get_param_valkind(t, j)));
                for (unsigned j = 0; j < wasm_func_type_get_result_count(t); ++j)
                    results.push_back(type_name(wasm_func_type_get_result_valkind(t, j)));
                item["params"] = params;
                item["results"] = results;
            }
            exports.push_back(std::move(item));
        }
        return exports;
    }

    Json call(const Json &args) {
        auto name = args.at(0).get<std::string>();
        auto type = functions.at(name);
        const auto &values = args.at(1);
        std::vector<wasm_val_t> in, out(wasm_func_type_get_result_count(type));
        if (values.size() != wasm_func_type_get_param_count(type))
            throw Error("wrong Wasm argument count");
        for (unsigned i = 0; i < values.size(); ++i)
            in.push_back(decode(wasm_func_type_get_param_valkind(type, i), values[i]));
        auto fn = wasm_runtime_lookup_function(inst, name.c_str());
        wasm_runtime_set_instruction_count_limit(env, INT32_MAX);
        if (!wasm_runtime_call_wasm_a(env, fn, out.size(), out.data(), in.size(), in.data())) {
            std::string error = wasm_runtime_get_exception(inst);
            wasm_runtime_clear_exception(inst);
            throw Error(error);
        }
        Json result = Json::array();
        for (auto v : out)
            result.push_back(encode(v));
        return result;
    }

    Json execute(const std::string &op, const Json &args, std::string &data) {
        if (op == "call")
            return call(args);
        if (op == "eval")
            throw Error("JavaScript evaluation requires a browser-backed WebAssembly instance");
        if (op == "get" || op == "set") {
            wasm_global_inst_t global {};
            if (!wasm_runtime_get_export_global_inst(
                    inst, args.at(0).get_ref<const std::string &>().c_str(), &global))
                throw Error("unknown exported global");
            if (global.kind > WASM_F64)
                throw Error("unsupported global type");
            const auto width = global.kind == WASM_I64 || global.kind == WASM_F64 ? 8 : 4;
            wasm_val_t v {};
            v.kind = global.kind;
            if (op == "get") {
                std::memcpy(&v.of, global.global_data, width);
                return Json::array({encode(v)});
            }
            if (!global.is_mutable)
                throw Error("immutable global");
            v = decode(global.kind, args.at(1));
            std::memcpy(global.global_data, &v.of, width);
            return Json::array();
        }
        const auto name = args.at(0).is_null() ? first_memory : args.at(0).get<std::string>();
        auto memory = wasm_runtime_lookup_memory(inst, name.c_str());
        if (!memory)
            throw Error("unknown exported memory");
        const uint64_t pages = wasm_memory_get_cur_page_count(memory);
        const uint64_t size = pages * wasm_memory_get_bytes_per_page(memory);
        if (op == "size")
            return Json::array({size});
        if (op == "grow") {
            if (!wasm_memory_enlarge(memory, args.at(1).get<uint32_t>()))
                throw Error("memory growth failed");
            return Json::array({pages});
        }
        auto offset = args.at(1).get<uint64_t>();
        auto length = op == "write" ? data.size() : args.at(2).get<uint64_t>();
        if (offset > size || length > size - offset)
            throw Error("memory access out of bounds");
        auto base = static_cast<char *>(wasm_memory_get_base_address(memory));
        if (op == "write") {
            if (length)
                std::memcpy(base + offset, data.data(), length);
            data.clear();
        } else if (op == "read") {
            if (length)
                data.assign(base + offset, length);
        } else
            throw Error("unknown Wasm operation");
        return Json::array();
    }
};

void run() {
    bool initialized = wasm_runtime_init();
    std::map<int, std::unique_ptr<Instance>> instances;
    for (;;) {
        Packet p;
        {
            std::unique_lock lock(mutex);
            wake.wait(lock, [] { return stopping || !requests.empty(); });
            if (stopping)
                break;
            p = std::move(requests.front());
            requests.pop_front();
        }
        Json reply;
        try {
            auto cmd = Json::parse(p.header);
            int id = cmd.at("id");
            std::string op = cmd.at("op");
            reply = {{"id", id},
                     {"request", cmd.value("request", 0)},
                     {"event", op == "load" ? "load" : "reply"}};
            if (op == "close") {
                instances.erase(id);
                continue;
            }
            if (!initialized)
                throw Error("WAMR initialization failed");
            if (op == "load") {
                auto instance = std::make_unique<Instance>();
                reply["values"] = instance->load(id, std::move(p.bytes), cmd.at("imports"));
                instances[id] = std::move(instance);
                p.bytes.clear();
            } else {
                reply["values"] = instances.at(id)->execute(op, cmd.at("args"), p.bytes);
            }
            emit(reply, std::move(p.bytes));
        } catch (const std::exception &e) {
            reply["error"] = e.what();
            emit(reply);
        }
    }
    instances.clear();
    if (initialized)
        wasm_runtime_destroy();
}

int send(lua_State *L) {
    LuaState lua(L);
    auto [s, n] = lua.get_string_data(1);
    auto [bytes, len] = lua.get_string_data(2);
    if (!s)
        lua.error("expected a Wasm command");
    {
        std::lock_guard lock(mutex);
        if (!worker.joinable())
            worker = std::thread(run);
        requests.push_back({std::string(s, n), std::string(bytes ? bytes : "", len)});
    }
    wake.notify_one();
    return 0;
}
int poll(lua_State *L) {
    Packet p;
    {
        std::lock_guard lock(mutex);
        if (replies.empty())
            return 0;
        p = std::move(replies.front());
        replies.pop_front();
    }
    LuaState lua(L);
    lua.push_string(p.header);
    lua.push_string(p.bytes);
    return 2;
}
} // namespace
EXPORT int gmod13_open(lua_State *L) {
    if (!lua_api().load())
        return 0;
    LuaState lua(L);
    lua.new_table();
    lua.push_function(send);
    lua.set_field(-2, "submit");
    lua.push_function(poll);
    lua.set_field(-2, "poll");
    lua.push_value(-1);
    lua.set_field(LUA_GLOBALSINDEX, "wasm");
    return 1;
}
EXPORT int gmod13_close(lua_State *) {
    {
        std::lock_guard lock(mutex);
        stopping = true;
    }
    wake.notify_one();
    if (worker.joinable())
        worker.join();
    requests.clear();
    replies.clear();
    stopping = false;
    lua_api().unload();
    return 0;
}
