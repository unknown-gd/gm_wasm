#pragma once

#include "lua_api.hpp"

#include <cstdlib>
#include <string_view>
#include <utility>

inline constexpr int LUA_REGISTRYINDEX = -10000;
inline constexpr int LUA_GLOBALSINDEX = -10002;
inline constexpr int LUA_TNIL = 0, LUA_TBOOLEAN = 1, LUA_TNUMBER = 3, LUA_TSTRING = 4, LUA_TFUNCTION = 6;

struct LuaState {
    lua_State *L;

    explicit LuaState(lua_State *state) : L(state) {}

    int top() const { return lua_api().lua_gettop(L); }
    void set_top(int index) const { lua_api().lua_settop(L, index); }
    int type(int index) const { return lua_api().lua_type(L, index); }
    double to_number(int index) const { return lua_api().lua_tonumber(L, index); }
    bool to_boolean(int index) const { return lua_api().lua_toboolean(L, index) != 0; }
    bool check_stack(int extra) const { return lua_api().lua_checkstack(L, extra) != 0; }

    void push_value(int index) const { lua_api().lua_pushvalue(L, index); }
    void push_nil() const { lua_api().lua_pushnil(L); }
    void push_boolean(bool value) const { lua_api().lua_pushboolean(L, value ? 1 : 0); }
    void push_number(double value) const { lua_api().lua_pushnumber(L, value); }
    void push_string(std::string_view text) const {
        lua_api().lua_pushlstring(L, text.data(), text.size());
    }
    void push_function(lua_CFunction func) const { lua_api().lua_pushcclosure(L, func, 0); }
    void new_table(int records = 3) const { lua_api().lua_createtable(L, 0, records); }
    void set_field(int index, const char *key) const { lua_api().lua_setfield(L, index, key); }
    void push_ref(int ref) const { lua_api().lua_rawgeti(L, LUA_REGISTRYINDEX, ref); }
    // Pops the value on top of the stack into the registry.
    int ref() const { return lua_api().luaL_ref(L, LUA_REGISTRYINDEX); }
    void unref(int ref) const { lua_api().luaL_unref(L, LUA_REGISTRYINDEX, ref); }
    bool pcall(int args, int results) const { return lua_api().lua_pcall(L, args, results, 0) == 0; }

    std::pair<const char *, std::size_t> get_string_data(int index) const {
        std::size_t length = 0;
        const char *data = lua_api().lua_tolstring(L, index, &length);
        return {data, length};
    }

    std::string_view get_string(int index) const {
        auto [data, length] = get_string_data(index);
        return data ? std::string_view(data, length) : std::string_view();
    }

    // lua_error longjmps. Call only after releasing any owned C++ locals.
    [[noreturn]] void error(std::string_view message) const {
        push_string(message);
        lua_api().lua_error(L);
        std::abort();
    }
};
