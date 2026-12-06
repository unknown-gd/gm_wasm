#pragma once

#include "lua_api.hpp"

#include <cstdlib>
#include <string_view>
#include <utility>

inline constexpr int LUA_GLOBALSINDEX = -10002;

struct LuaState {
    lua_State *L;

    explicit LuaState(lua_State *state) : L(state) {}

    void push_value(int index) const { lua_api().lua_pushvalue(L, index); }
    void push_nil() const { lua_api().lua_pushnil(L); }
    void push_string(std::string_view text) const {
        lua_api().lua_pushlstring(L, text.data(), text.size());
    }
    void push_function(lua_CFunction func) const { lua_api().lua_pushcclosure(L, func, 0); }
    void new_table() const { lua_api().lua_createtable(L, 0, 3); }
    void set_field(int index, const char *key) const { lua_api().lua_setfield(L, index, key); }

    std::pair<const char *, std::size_t> get_string_data(int index) const {
        std::size_t length = 0;
        const char *data = lua_api().lua_tolstring(L, index, &length);
        return {data, length};
    }

    // lua_error longjmps. Call only after releasing any owned C++ locals.
    [[noreturn]] void error(std::string_view message) const {
        push_string(message);
        lua_api().lua_error(L);
        std::abort();
    }
};
