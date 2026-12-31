#include "engine.hpp"
#include "harness.hpp"
#include <chrono>
#include <cmath>
#include <thread>

using namespace gmwasm;
using Clock = std::chrono::steady_clock;

static std::unique_ptr<Instance> load(const std::string &name, Options options = {}) {
    std::string error;

    auto instance = Instance::load(fixture(name), {}, options, error);
    CHECK_MSG(instance != nullptr, error);

    return instance;
}

TEST(deadline_terminates_infinite_loop_and_instance_stays_usable) {
    auto instance = load("basic");
    std::vector<Value> out;
    std::string error;

    const auto start = Clock::now();
    CHECK(
        !instance->call(instance->function("spin"), {}, out, std::chrono::milliseconds(50), error));
    const auto elapsed = Clock::now() - start;
    CHECK_MSG(error.find("deadline") != std::string::npos, error);
    CHECK(elapsed < std::chrono::seconds(2));

    CHECK_MSG(instance->call(instance->function("add"),
                             {Value::i32(20), Value::i32(22)},
                             out,
                             std::chrono::milliseconds(50),
                             error),
              error);
    CHECK(out.size() == 1 && out[0].of.i32 == 42);
}

static Value call1(Instance &instance, const char *name, std::vector<Value> args) {
    std::vector<Value> out;
    std::string error;
    CHECK_MSG(instance.call(instance.function(name), args, out, Instance::no_deadline, error),
              error);
    CHECK(out.size() == 1);
    return out[0];
}

TEST(values_keep_i64_extremes_negative_zero_and_nan) {
    auto instance = load("basic");
    CHECK(call1(*instance, "echo64", {Value::i64(INT64_MAX)}).of.i64 == INT64_MAX);
    CHECK(call1(*instance, "echo64", {Value::i64(INT64_MIN)}).of.i64 == INT64_MIN);
    CHECK(std::signbit(call1(*instance, "echof", {Value::f64(-0.0)}).of.f64));
    const double nan = call1(*instance, "echof", {Value::f64(std::nan(""))}).of.f64;
    CHECK(nan != nan);
    // JS ToInt32 coercion for doubles passed to i32 parameters
    CHECK(call1(*instance, "add", {Value::f64(4294967295.0), Value::f64(1.9)}).of.i32 == 0);
}

TEST(multi_value_results_and_traps) {
    auto instance = load("basic");
    std::vector<Value> out;
    std::string error;

    CHECK_MSG(instance->call(instance->function("pair"), {}, out, Instance::no_deadline, error),
              error);
    CHECK(out.size() == 2 && out[0].of.i32 == 5 && out[1].of.f64 == -0.5);
    CHECK(!instance->call(instance->function("trap"), {}, out, Instance::no_deadline, error));
    CHECK_MSG(error == "unreachable", error);
    CHECK(!instance->call(
        instance->function("add"), {Value::i32(1)}, out, Instance::no_deadline, error));
    CHECK_MSG(error.find("expects 2 arguments") != std::string::npos, error);
    CHECK(instance->function("missing") == -1);
}

TEST(memory_bounds_growth_and_globals) {
    auto instance = load("basic");
    std::string error, data;
    uint64_t size = 0, previous = 0;

    CHECK(instance->memory_size("", size, error) && size == 65536);
    CHECK(instance->grow("", 1, previous, error) && previous == 1);
    CHECK(instance->write("", 65535, std::string("a\0b", 3), error));
    CHECK(instance->read("", 65535, 3, data, error) && data == std::string("a\0b", 3));
    CHECK(!instance->read("", 131071, 2, data, error));
    CHECK_MSG(error == "memory access out of bounds", error);
    CHECK(!instance->grow("", 10, previous, error));

    Value counter;

    CHECK(instance->get_global("counter", counter, error) && counter.of.i64 == -1);
    CHECK(instance->set_global("counter", Value::i64(INT64_MAX), error));
    CHECK(instance->get_global("counter", counter, error) && counter.of.i64 == INT64_MAX);
    CHECK(!instance->get_global("nope", counter, error));
}

TEST(host_imports_return_values_and_can_trap) {
    std::string error;

    Resolver resolver = [](const Import &import, size_t) -> HostFunction {
        if (import.name == "scale")
            return [](const std::vector<Value> &args, std::vector<Value> &results, std::string &) {
                results[0] = Value::f64(args[0].of.i32 * args[1].of.f64);
                return true;
            };
        return [](const std::vector<Value> &, std::vector<Value> &, std::string &error) {
            error = "nope";
            return false;
        };
    };

    auto instance = Instance::load(fixture("imports"), resolver, {}, error);

    CHECK_MSG(instance, error);
    CHECK(call1(*instance, "apply", {Value::i32(3), Value::f64(1.5)}).of.f64 == 4.5);

    std::vector<Value> out;

    CHECK(!instance->call(instance->function("boom"), {}, out, Instance::no_deadline, error));
    CHECK_MSG(error == "env.fail: nope", error);
}

TEST(unbound_imports_fail_to_load_with_their_name) {
    std::string error;

    CHECK(Instance::load(fixture("imports"), {}, {}, error) == nullptr);
    CHECK_MSG(error == "missing host import env.scale", error);
}

static void check_wasi_shim(const std::string &extension) {
    std::string printed, error;
    Options options;

    options.allow_aot = extension == ".aot";
    options.output = [&](int fd, std::string_view text) {
        printed += std::to_string(fd) + ":" + std::string(text);
    };

    auto instance = Instance::load(fixture("wasi", extension.c_str()), {}, options, error);

    CHECK_MSG(instance, error);
    CHECK(call1(*instance, "hello", {}).of.i32 == 0);
    CHECK_MSG(printed == "1:hello\n", printed);
    CHECK(call1(*instance, "random", {}).of.i32 == 0);

    std::string bytes;

    CHECK(instance->read("", 128, 16, bytes, error) && bytes != std::string(16, '\0'));
    CHECK(call1(*instance, "open", {}).of.i32 == 52); // ENOSYS

    std::vector<Value> out;

    CHECK(!instance->call(instance->function("quit"), {}, out, Instance::no_deadline, error));
    CHECK_MSG(error == "exit(3)", error);
}

TEST(wasi_shim_writes_output_fills_random_and_denies_files) {
    check_wasi_shim(".wasm");
}

TEST(simd_and_tail_calls_run) {
    auto instance = load("modern");

    CHECK(call1(*instance, "simd_dot", {Value::i32(1), Value::i32(1), Value::i32(1), Value::i32(1)})
              .of.i32 == 10);

    // a million return_calls must not overflow the 256 KiB stack
    CHECK(call1(*instance, "count", {Value::i64(1000000), Value::i64(0)}).of.i64 == 1000000);
}

TEST(terminate_from_another_thread_stops_a_running_call) {
    auto instance = load("basic");

    std::thread killer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        instance->terminate();
    });

    std::vector<Value> out;
    std::string error;

    CHECK(!instance->call(instance->function("spin"), {}, out, Instance::no_deadline, error));

    killer.join();

    CHECK_MSG(error == "terminated", error);
    CHECK(!instance->call(instance->function("add"),
                          {Value::i32(1), Value::i32(2)},
                          out,
                          Instance::no_deadline,
                          error));
}

TEST(aot_bytes_are_refused_unless_allowed) {
    std::string error;
    const std::string aot("\0aot\x03\0\0\0", 8);

    CHECK(Instance::load(aot, {}, {}, error) == nullptr);
#if GM_WASM_AOT
    CHECK_MSG(error.find("trusted") != std::string::npos, error);
#else
    CHECK_MSG(error == "AOT modules are not supported by this build", error);

    Options options;
    options.allow_aot = true;
    CHECK(Instance::load(aot, {}, options, error) == nullptr);
    CHECK_MSG(error == "AOT modules are not supported by this build", error);
#endif
}

#if GM_WASM_AOT_FIXTURES
static std::unique_ptr<Instance> load_aot(const std::string &name, Resolver resolver = {}) {
    Options options;
    options.allow_aot = true;

    std::string error;
    auto instance = Instance::load(fixture(name, ".aot"), std::move(resolver), options, error);
    CHECK_MSG(instance != nullptr, error);

    return instance;
}

TEST(aot_module_runs_values_imports_and_memory) {
    auto instance = load_aot("basic");
    CHECK(call1(*instance, "add", {Value::i32(20), Value::i32(22)}).of.i32 == 42);
    CHECK(call1(*instance, "echo64", {Value::i64(INT64_MIN)}).of.i64 == INT64_MIN);
    CHECK(std::signbit(call1(*instance, "echof", {Value::f64(-0.0)}).of.f64));

    std::string error;
    CHECK(instance->write("", 100, "\x7f", error));
    CHECK(call1(*instance, "load8", {Value::i32(100)}).of.i32 == 0x7f);

    Resolver resolver = [](const Import &, size_t) -> HostFunction {
        return [](const std::vector<Value> &args, std::vector<Value> &results, std::string &) {
            results.empty() ? void() : void(results[0] = Value::f64(args[0].of.i32 * args[1].of.f64));
            return true;
        };
    };
    auto imports = load_aot("imports", resolver);
    CHECK(call1(*imports, "apply", {Value::i32(3), Value::f64(1.5)}).of.f64 == 4.5);
}

// wamrc knows the WASI functions of its own libc: calling them directly instead of through the runtime crashes.
TEST(aot_module_calls_the_wasi_shim) {
    check_wasi_shim(".aot");
}

TEST(aot_out_of_bounds_access_traps_instead_of_crashing) {
    auto instance = load_aot("basic");
    std::vector<Value> out;
    std::string error;

    // memory is one 64 KiB page: --bounds-checks=1 must turn this into a trap
    CHECK(!instance->call(
        instance->function("load8"), {Value::i32(0x7fffffff)}, out, Instance::no_deadline, error));
    CHECK_MSG(error == "out of bounds memory access", error);
    CHECK(call1(*instance, "add", {Value::i32(1), Value::i32(2)}).of.i32 == 3);
}

// Native frames: --stack-bounds-checks=1 must trap before the thread's stack overflows.
TEST(aot_runaway_recursion_traps_instead_of_crashing) {
    auto instance = load_aot("basic");
    std::vector<Value> out;
    std::string error;

    CHECK(!instance->call(
        instance->function("recurse"), {Value::i32(0)}, out, Instance::no_deadline, error));
    CHECK_MSG(error.find("stack overflow") != std::string::npos, error);
    CHECK(call1(*instance, "add", {Value::i32(1), Value::i32(2)}).of.i32 == 3);
}

// Red with stock wamrc: it emits the suspend-flag checks only for shared memory, so this hangs.
// patches/wamrc-host.patch (flake output `wamrc`) emits them for every module.
TEST(aot_deadline_and_terminate_stop_a_running_loop) {
    auto instance = load_aot("basic");
    std::vector<Value> out;
    std::string error;

    // --enable-multi-thread emits the suspend-flag checks wasm_runtime_terminate relies on
    CHECK(
        !instance->call(instance->function("spin"), {}, out, std::chrono::milliseconds(50), error));
    CHECK_MSG(error.find("deadline") != std::string::npos, error);
    CHECK(call1(*instance, "add", {Value::i32(1), Value::i32(2)}).of.i32 == 3);

    std::thread killer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        instance->terminate();
    });
    CHECK(!instance->call(instance->function("spin"), {}, out, Instance::no_deadline, error));
    killer.join();
    CHECK_MSG(error == "terminated", error);
}
#endif

TEST(concurrent_loads_keep_their_own_import_bindings) {
    auto worker = [](double factor, bool &ok) {
        for (int i = 0; i < 50; ++i) {
            std::string error;
            Resolver resolver = [factor](const Import &, size_t) -> HostFunction {
                return [factor](const std::vector<Value> &args,
                                std::vector<Value> &results,
                                std::string &) {
                    if (!results.empty())
                        results[0] = Value::f64(args[1].of.f64 * factor);
                    return true;
                };
            };

            auto instance = Instance::load(fixture("imports"), resolver, {}, error);
            std::vector<Value> out;

            if (!instance ||
                !instance->call(instance->function("apply"),
                                {Value::i32(0), Value::f64(2)},
                                out,
                                Instance::no_deadline,
                                error) ||
                out[0].of.f64 != 2 * factor) {
                ok = false;
                return;
            }
        }

        ok = true;
    };

    bool a = false, b = false;

    std::thread first(worker, 3.0, std::ref(a)), second(worker, 5.0, std::ref(b));

    first.join();
    second.join();
    CHECK(a && b);
}
