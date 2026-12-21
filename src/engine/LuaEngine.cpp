// ReSharper disable CppParameterMayBeConstPtrOrRef
// ReSharper disable CppParameterMayBeConst
// ReSharper disable CppLocalVariableMayBeConst
// ReSharper disable CppTooWideScopeInitStatement
#include <Geode/Geode.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <unordered_set>

#include "LuaEngine.hpp"
#include "LuaUtils.hpp"
#include "LuaModules.hpp"

#include "../../external/lua/upstream/lstate.h"
#include "../utils/GridInfo.hpp"
#include "../utils/ScriptLoader.hpp"
#include "../utils/Settings.hpp"

using namespace std::string_literals;
using namespace geode::prelude;

LuaEngine* LuaEngine::instance;

//this was used i think for debugging some assembly stuff in Lua
//not needed anymore in release builds
/*void hook_abort() {
    log::error("abort called");
    __builtin_debugtrap();
}
$execute {
    auto result = Mod::get()->hook(
        reinterpret_cast<void*>(
            getNonVirtual(&abort)
        ),
        &hook_abort,
        "abort",
        tulip::hook::TulipConvention::Cdecl
    );
    if (!result) log::error("could not hook abort: ", result.err().value());
}*/

static inline int luaPanic(lua_State* L) {
    if (lua_isstring(L, -1)) {
        log::error("Lua panic triggered: {}", lua_tostring(L, -1));
    } else {
        log::error("Lua panic triggered with no error info");
    }
    //something went horribly wrong, manually trigger a crash so at least Lua doesn't abort() and we can get some error info
    //*reinterpret_cast<volatile int*>(0) = 1;
    __builtin_debugtrap();
    return 0;
}
void LuaEngine::init() {
    log::info("Initializing Lua engine...");
    if (!tryLock())
        log::warn("The Lua engine is already locked before initialization, things might break!");
    //if (!lj_test()) __builtin_debugtrap();

    //stateSetup();
    consoleLines.push_back("");

    class Updater : public CCObject {
    public:
        LuaEngine* engine;
        explicit Updater(LuaEngine* newEngine) {
            engine = newEngine;
        }

        void update(float dt) override {
            engine->update(dt);
        }
    };

    updater = new Updater(this);
    CCScheduler::get()->scheduleUpdateForTarget(updater, 0, false);

    unlock();
}
template<int (*ReturnHandler)(lua_State*, int)>
static int coroutineResumeContinuation(lua_State* L, int, lua_KContext ctx) {
    //believe me i would love not to reinterpret_cast here but we are in C land :/
    lua_State* co = reinterpret_cast<lua_State*>(ctx);

    if (lua_gettop(L) > 1) {
        return luaL_error(L, "invalid engine resume, should have no parameters");
    }

    int nCoRets;
    int status = lua_resume(co, L, 0, &nCoRets);
    return doPostResume<ReturnHandler>(L, co, status, nCoRets);
}
template<int (*ReturnHandler)(lua_State*, int)>
int doPostResume(lua_State* L, lua_State* co, int status, int nCoRets) {
    //based on luaB_coresume from lcorolib.c
    LuaEngine* engine = LuaEngine::get(L);
    if (status == LUA_YIELD && engine->executionStatus.type == YIELDING) {
        //YIELDING means the whole Lua engine is supposed to be suspended
        //so we yield again to bubble the yield up to the main thread
        if (nCoRets > 0)
            luaL_error(L, "invalid engine yield, should have no parameters");
        return lua_yieldk(L, 0, reinterpret_cast<lua_KContext>(co), &coroutineResumeContinuation<ReturnHandler>);
    } else if (status == LUA_OK || status == LUA_YIELD) {
        if (!lua_checkstack(L, nCoRets + 1)) {
            lua_pop(co, nCoRets); //not enough space to move the results, so just destroy them
            lua_pushboolean(L, false);
            lua_pushliteral(L, "too many results to resume");
            return ReturnHandler(L, 2);
        }
        lua_pushboolean(L, true);
        lua_xmove(co, L, nCoRets); //move the results
        return ReturnHandler(L, nCoRets + 1);
    } else {
        lua_pushboolean(L, false);
        lua_xmove(co, L, 1); //move the error message
        return ReturnHandler(L, 2);
    }
}
static int customCoroutineResume(lua_State* L) {
    //based on luaB_coresume from lcorolib.c
    int nArgs = lua_gettop(L);

    lua_State* co = lua_tothread(L, 1);
    luaL_argexpected(L, co, 1, "thread");

    int nCoArgs = nArgs - 1;
    if (!lua_checkstack(co, nCoArgs)) {
        lua_pushboolean(L, false);
        lua_pushliteral(L, "too many arguments to resume");
        return 2;
    }
    lua_xmove(L, co, nCoArgs); //move arguments to coroutine
    int nCoRets;
    int status = lua_resume(co, L, nCoArgs, &nCoRets);
    //having a lambda as a template parameter is so cursed
    return doPostResume<[](lua_State*, int r) { return r; }>(L, co, status, nCoRets);
}
static int coroutineWrapperReturn(lua_State* L, int nPostResumeRets) {
    bool success = lua_toboolean(L, -nPostResumeRets);
    if (success) {
        return nPostResumeRets - 1;
    } else {
        if (nPostResumeRets != 2)
            return luaL_error(L, "solar bitflip is uncool >:(");
        return lua_error(L);
    }
}
static int coroutineWrapper(lua_State* L) {
    int nArgs = lua_gettop(L);

    lua_State* co = lua_tothread(L, lua_upvalueindex(1));

    if (!lua_checkstack(co, nArgs)) {
        return luaL_error(L, "too many arguments to resume");
    }
    lua_xmove(L, co, nArgs); //move arguments to coroutine
    int nCoRets;
    int status = lua_resume(co, L, nArgs, &nCoRets);
    return doPostResume<&coroutineWrapperReturn>(L, co, status, nCoRets);
}
static int customCoroutineWrap(lua_State* L) {
    //based on luaB_cowrap from lcorolib.c
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_State* co = lua_newthread(L);
    lua_pushvalue(L, 1);
    //in Lua C api, coroutines ("threads") are not technically bound to functions
    //instead the function must be pushed as the first element of the stack for the new coroutine
    lua_xmove(L, co, 1);
    lua_pushcclosure(L, &coroutineWrapper, 1);
    return 1;
}
void LuaEngine::stateSetup() {
    //lua.~state();
    stateDestroy();
    lua = sol::state();
    lua_atpanic(lua, &luaPanic);
    lua_setwarnf(lua.lua_state(), [](void* ud, const char* msg, int tocont) {
        if (msg) {
            std::string str = msg;
            if (str.size() == 0) return;
            log::warn("Lua warning emitted: {}", str);
        }
    }, nullptr);
    //debugTrap();

    *static_cast<LuaEngine**>(lua_getextraspace(lua.lua_state())) = this;

    lua.open_libraries(sol::lib::base,
        sol::lib::math,
        sol::lib::string,
        sol::lib::table,
        sol::lib::utf8,
        sol::lib::coroutine,
        sol::lib::os,
        sol::lib::debug);
    luaAddIO(lua);

    lua["loadfile"] = sol::nil;
    lua["dofile"] = sol::nil;
    if (!Settings::luaAllowBytecodeLoading()) {
        lua["load"] = sol::as_function([](lua_State* L) {
            constexpr int RESERVEDSLOT = 5;
            //following from lbaselib.c (y u no header file)
            struct dummy {
                static int load_aux (lua_State *L, int status, int envidx) {
                    if (__builtin_expect(status == LUA_OK, 1)) {
                        if (envidx != 0) {  /* 'env' parameter? */
                            lua_pushvalue(L, envidx);  /* environment for loaded function */
                            if (!lua_setupvalue(L, -2, 1))  /* set it as 1st upvalue */
                            lua_pop(L, 1);  /* remove 'env' if not used by previous call */
                        }
                        return 1;
                    }
                    else {  /* error (message is on top of the stack) */
                        luaL_pushfail(L);
                        lua_insert(L, -2);  /* put before error message */
                        return 2;  /* return fail plus error message */
                    }
                }
                /*
                ** Reader for generic 'load' function: 'lua_load' uses the
                ** stack for internal stuff, so the reader cannot change the
                ** stack top. Instead, it keeps its resulting string in a
                ** reserved slot inside the stack.
                */
                static const char *generic_reader (lua_State *L, void *ud, size_t *size) {
                    (void)(ud);  /* not used */
                    luaL_checkstack(L, 2, "too many nested functions");
                    lua_pushvalue(L, 1);  /* get function */
                    lua_call(L, 0, 1);  /* call it */
                    if (lua_isnil(L, -1)) {
                      lua_pop(L, 1);  /* pop result */
                      *size = 0;
                      return nullptr;
                    }
                    else if (__builtin_expect(!lua_isstring(L, -1), 0))
                        luaL_error(L, "reader function must return a string");
                    lua_replace(L, RESERVEDSLOT);  /* save string in reserved slot */
                    return lua_tolstring(L, RESERVEDSLOT, size);
                }
            };

            size_t inLen;
            const char* inStr = lua_tolstring(L, 1, &inLen);
            int env = (!lua_isnone(L, 4) ? 4 : 0);
            int status;
            if (inStr != nullptr) {
                const char* chunkName = luaL_optstring(L, 2, inStr);
                status = luaL_loadbufferx(L, inStr, inLen, chunkName, "t");
            } else {
                const char* chunkName = luaL_optstring(L, 2, "=(load)");
                luaL_checktype(L, 1, LUA_TFUNCTION);
                lua_settop(L, RESERVEDSLOT);
                status = lua_load(L, dummy::generic_reader, nullptr, chunkName, "t");
            }
            return dummy::load_aux(L, status, env);
        });
    }

    lua["os"]["execute"] = sol::nil;
    lua["os"]["exit"] = sol::nil;
    lua["os"]["getenv"] = sol::nil;
    lua["os"]["remove"] = sol::nil;
    lua["os"]["rename"] = sol::nil;
    lua["os"]["tmpname"] = sol::nil;
    lua["os"]["setlocale"] = sol::nil;

    lua.set_function("errtest", [](sol::this_state L) {
        luaL_error(L, "test error");
    });

    if (!Settings::luaAllowDebugLibrary()) {
        auto newDebug = lua.create_table_with("traceback", lua["debug"]["traceback"]);
        lua["debug"] = newDebug;
    }

    lua["coroutine"]["resume"] = sol::as_function(&customCoroutineResume);
    lua["coroutine"]["wrap"] = sol::as_function(&customCoroutineWrap);

    auto engineTable = lua.create_table(0, 1);
    engineTable.set_function("sleep", [](lua_State* L) -> int {
        auto duration = luaL_checknumber(L, 1);
        auto engine = LuaEngine::get(L);
        if (!engine->isAsynchronous())
            return luaL_error(L, "script is not running in asynchronous mode, will not block main thread");
        engine->executionStatus.type = YIELDING;
        engine->executionStatus.yieldType = SLEEPING;
        engine->executionStatus.yieldData.remainingSleepDuration = duration;
        return lua_yield(L, 0);
    });

    engineTable.set_function("readFile", [](lua_State* L) -> int {
        namespace fs = std::filesystem;

        auto str = checkStringView(L, 1);

        fs::path path = str;
        path = path.lexically_normal();

        auto workDir = ScriptLoader::get()->getWorkDir();
        auto realPath = workDir / path;

        if (path.string().starts_with(".."s) || !realPath.is_absolute() || !fs::exists(realPath)) {
            lua_pushnil(L);
            pushConstantString<"file does not exist">(L);
            return 2;
        } else if (fs::is_directory(realPath)) {
            lua_pushnil(L);
            pushConstantString<"path refers to a directory">(L);
        }
        std::ifstream file(realPath, std::ios::binary);
        if (file.fail() || !file.is_open()) {
            lua_pushnil(L);
            auto msg = fmt::format("failed to open file \"{}\": ", str, strerror(errno));
            lua_pushlstring(L, msg.data(), msg.size());
            return 2;
        }
        file.seekg(0, std::ios::end);
        size_t size = file.tellg();
        file.seekg(0, std::ios::beg);

        luaL_Buffer buf;
        luaL_buffinitsize(L, &buf, size);
        if (!file.read(luaL_buffaddr(&buf), size)) {
            lua_pushnil(L);
            auto msg = fmt::format("failed to read file \"{}\": ", str, strerror(errno));
            lua_pushlstring(L, msg.data(), msg.size());
            return 2;
        }
        file.close();

        luaL_pushresultsize(&buf, size);
        return 1;
    });
    engineTable.set_function("writeFile", [](lua_State* L) -> int {
        namespace fs = std::filesystem;

        auto pathStr = checkStringView(L, 1);
        auto data = checkStringView(L, 2);

        fs::path path = pathStr;
        path = path.lexically_normal();

        auto workDir = ScriptLoader::get()->getWorkDir();
        auto realPath = workDir / path;

        if (path.string().starts_with(".."s) || !realPath.is_absolute()) {
            lua_pushboolean(L, false);
            pushConstantString<"invalid file path">(L);
            return 2;
        } else if (fs::is_directory(realPath)) {
            lua_pushboolean(L, false);
            pushConstantString<"path refers to a directory">(L);
        }
        if (path.has_parent_path() && !fs::is_directory(workDir / path.parent_path())) {
            fs::create_directories(workDir / path.parent_path());
        }
        std::ofstream file(realPath, std::ios::binary);
        if (file.fail() || !file.is_open()) {
            lua_pushboolean(L, false);
            auto msg = fmt::format("failed to open file \"{}\": ", pathStr, strerror(errno));
            lua_pushlstring(L, msg.data(), msg.size());
            return 2;
        }

        if (!file.write(data.data(), data.size())) {
            lua_pushboolean(L, false);
            auto msg = fmt::format("failed to write file \"{}\": ", pathStr, strerror(errno));
            lua_pushlstring(L, msg.data(), msg.size());
            return 2;
        }
        file.close();

        lua_pushboolean(L, true);
        return 1;
    });
    engineTable.set_function("removeFile", [](lua_State* L) -> int {
        namespace fs = std::filesystem;

        if (!lua_isnoneornil(L, 2) && !lua_isboolean(L, 2))
            return luaL_typeerror(L, 2, "boolean");
        auto str = checkStringView(L, 1);
        bool recursive = lua_toboolean(L, 2);

        fs::path path = str;
        path = path.lexically_normal();

        auto workDir = ScriptLoader::get()->getWorkDir();
        auto realPath = workDir / path;

        if (path.string().starts_with(".."s) || !realPath.is_absolute() || !fs::exists(realPath)) {
            lua_pushboolean(L, false);
            pushConstantString<"file does not exist">(L);
            return 2;
        }

        if (fs::is_directory(realPath)) {
            if (fs::is_empty(realPath)) {
                fs::remove(realPath);
            } else if (recursive) {
                fs::remove_all(realPath);
            } else {
                lua_pushboolean(L, false);
                pushConstantString<"directory is not empty; specify 2nd argument true to delete recursively">(L);
                return 2;
            }
        } else {
            fs::remove(realPath);
        }

        lua_pushboolean(L, true);
        return 1;
    });
    engineTable.set_function("makeDir", [](lua_State* L) -> int {
        namespace fs = std::filesystem;

        auto pathStr = checkStringView(L, 1);

        fs::path path = pathStr;
        path = path.lexically_normal();

        auto workDir = ScriptLoader::get()->getWorkDir();
        auto realPath = workDir / path;

        if (path.string().starts_with(".."s) || !realPath.is_absolute()) {
            lua_pushboolean(L, false);
            pushConstantString<"invalid file path">(L);
            return 2;
        } else if (fs::exists(realPath)) {
            lua_pushboolean(L, false);
            pushConstantString<"file/directory already exists">(L);
        }
        fs::create_directories(realPath);

        lua_pushboolean(L, true);
        return 1;
    });
    engineTable.set_function("exists", [](lua_State* L) -> int {
        namespace fs = std::filesystem;

        auto pathStr = checkStringView(L, 1);

        fs::path path = pathStr;
        path = path.lexically_normal();

        auto workDir = ScriptLoader::get()->getWorkDir();
        auto realPath = workDir / path;

        if (path.string().starts_with(".."s) || !realPath.is_absolute() || !fs::exists(realPath)) {
            lua_pushboolean(L, false);
            return 1;
        }
        if (fs::is_directory(realPath)) {
            pushConstantString<"directory">(L);
        } else {
            pushConstantString<"file">(L);
        }
        return 1;
    });
    engineTable.set_function("listFiles", [](lua_State* L) -> int {
        namespace fs = std::filesystem;

        auto str = checkStringView(L, 1);

        fs::path path = str;
        path = path.lexically_normal();

        auto workDir = ScriptLoader::get()->getWorkDir();
        auto realPath = workDir / path;

        if (path.string().starts_with(".."s) || !realPath.is_absolute() || !fs::exists(realPath)) {
            lua_pushnil(L);
            pushConstantString<"directory does not exist">(L);
            return 2;
        } else if (!fs::is_directory(realPath)) {
            lua_pushnil(L);
            pushConstantString<"path does not refer to a directory">(L);
        }

        lua_newtable(L);
        int i = 1;
        for (auto entry : fs::directory_iterator(realPath)) {
            auto name = entry.path().filename().string();
            if (fs::is_directory(entry.path())) name.append("/"s);
            lua_pushlstring(L, name.data(), name.size());
            lua_seti(L, -2, i);

            i++;
        }
        return 1;
    });

    lua["engine"] = engineTable;
}
void LuaEngine::stateDestroy() {
    if (lua.lua_state() != nullptr) {
        lua_settop(lua.lua_state(), 0);
        lua = nullptr;
        editor = nullptr;
    }
}

// Taille de grille réellement utilisée par l'éditeur.
// DrawGridLayer::m_gridSize n'est pas fiable quand des mods (Good Grid, Tinker...)
// réécrivent ou pilotent la grille : on lit donc d'abord les champs d'EditorUI
// (grille personnalisée, puis taille courante), et DrawGridLayer en dernier recours.
static float getEditorGridSize(EditorUI* editor) {
    auto valid = [](float v) {
        return std::isfinite(v) && v > 0.01f && v < 10000.0f;
    };

    // Grille de Good Grid / Tinker (taille X ; l'axe Y est dans getActiveGrid).
    if (auto external = getExternalGridInfo(editor)) {
        return external->sizeX;
    }

    if (editor->m_customGridEnabled && valid(editor->m_customGridSize)) {
        return editor->m_customGridSize;
    }
    if (valid(editor->m_gridSize)) {
        return editor->m_gridSize;
    }

    auto layer = editor->m_editorLayer;
    if (layer != nullptr && layer->m_drawGridLayer != nullptr &&
        valid(layer->m_drawGridLayer->m_gridSize)) {
        return layer->m_drawGridLayer->m_gridSize;
    }

    return 30.0f;
}


void LuaEngine::editorSetup(EditorUI* editor) {
    //log::info("begin editor setup");
    this->editor = editor;

    log::debug("adding enums");
    luaAddEnums(lua);
    log::debug("adding usertypes");
    luaAddUsertypes(lua, editor);

    luaAddSmartArray(lua);

    log::debug("adding editor API");
    sol::table editorTable = lua.create_table("editor");
    editorTable.set_function("getSelectedObjects", [](curengine engine, sol::this_state lua) {
        auto editor = engine->editor;
        if (editor->m_selectedObject != nullptr) {
            return sol::table::create_with<int, sol::object>(lua.lua_state(), 1, wrapGameObject(lua, editor->m_selectedObject));
        }
        return wrapArrayOfGameObjects(lua, editor->m_selectedObjects);
    });
    editorTable.set_function("getSelectedObject", [](curengine engine, sol::this_state lua) -> sol::object {
        GameObject* selected = engine->editor->m_selectedObject;
        if (selected == nullptr) return sol::nil;
        return wrapGameObject(lua, selected);
    });
    editorTable.set_function("setSelectedObjects", [](sol::lua_table objects, curengine engine) {
        engine->editor->deselectAll();
        CCArrayExt<GameObject> array;
        for (int i = 1; i <= objects.size(); i++) {
            auto object = objects.raw_get<sol::optional<GameObject*>>(i);
            if (!object.has_value() || !gameObjectExists(object.value())) continue;
            array.push_back(object.value());
        }
        engine->editor->selectObjects(array.inner(), true);
        updateEditorSelection(engine->editor);
    });
    editorTable.set_function("setSelectedObject", [](GameObject* object, curengine engine, sol::this_state lua) {
        checkObjectExists(lua, object);
        engine->editor->deselectAll();
        CCArrayExt<GameObject> array;
        array.push_back(object);
        engine->editor->selectObjects(array.inner(), true);
        updateEditorSelection(engine->editor);
    });
    editorTable.set_function("getAllObjects", [](curengine engine, sol::this_state lua) {
        sol::state_view state(lua);
        return wrapArrayOfGameObjects(state, engine->editor->m_editorLayer->m_objects);
    });
    editorTable.set_function("createObject", [](int id, curengine engine) -> sol::object {
        auto object = safeCreateObject(engine->editor, id, {0, 0});
        if (object == nullptr) return sol::nil;

        return wrapGameObject(engine->lua, object);
    });
    editorTable.set_function("loadObjects", [](std::string data, curengine engine, sol::this_state lua) {
        sol::state_view state(lua);
        return wrapArrayOfGameObjects(state, engine->editor->m_editorLayer->createObjectsFromString(data, true, true));
    });
    editorTable.set_function("saveObjects", [](sol::lua_table objects, curengine engine) {
        auto editorLayer = engine->editor->m_editorLayer;
        std::string ret;
        //size of the smallest object string (default block at 0, 0) plus delimiter is 12
        //so this should be a reasonable estimate for the minimum size needed
        ret.reserve(12 * objects.size());
        for (int i = 1; i <= objects.size(); i++) {
            auto object = objects.raw_get<sol::optional<GameObject*>>(i);
            if (!object.has_value() || !gameObjectExists(object.value())) continue;
            ret.append(object.value()->getSaveString(editorLayer));
            ret.append(";"s);
        }
        return ret;
    });
    editorTable.set_function("saveObject", [](GameObject* object, curengine engine, sol::this_state lua) {
        checkObjectExists(lua, object);
        std::string ret = object->getSaveString(engine->editor->m_editorLayer);
        return ret;
    });
    editorTable.set_function("removeObjects", [](sol::lua_table objects, curengine engine) {
        auto editor = engine->editor;
        for (int i = 1; i <= objects.size(); i++) {
            auto object = objects.raw_get<sol::optional<GameObject*>>(i);
            if (!object.has_value() || !gameObjectExists(object.value())) continue;
            safeDeleteObject(editor, object.value());
        }
    });
    editorTable.set_function("removeObject", [](GameObject* object, curengine engine, sol::this_state lua) {
        checkObjectExists(lua, object);
        safeDeleteObject(engine->editor, object);
    });
    log::debug("added editor properties 1");

    editorTable.set_function("getGroupParent", [](int group, curengine engine, sol::this_state lua) -> sol::object {
        auto object = engine->editor->m_editorLayer->getGroupParent(group);
        return (object != nullptr) ? wrapGameObject(lua, object) : sol::nil;
    });
    editorTable.set_function("setGroupParent", [](int group, GameObject* object, curengine engine, sol::this_state lua) {
        checkObjectExists(lua, object);

        auto editorLayer = engine->editor->m_editorLayer;
        if (object->addToGroup(group) != 0) {
            editorLayer->addToGroup(object, group, false);
            editorLayer->setGroupParent(object, group);
            return true;
        }
        return false;
    });
    editorTable.set_function("removeGroupParent", [](int group, sol::optional<GameObject*> object, curengine engine, sol::this_state lua) {
        auto editorLayer = engine->editor->m_editorLayer;
        GameObject* target = object.has_value() ? object.value() : editorLayer->getGroupParent(group);
        if (target != nullptr && gameObjectExists(target)) {
            if (auto arr = static_cast<CCArray*>(editorLayer->m_parentGroupIDs->objectForKey(target->m_uniqueID))) {
                for (int i = static_cast<int>(arr->count()) - 1; i >= 0; i--) {
                    if (auto idObj = static_cast<CCInteger*>(arr->objectAtIndex(i)); idObj && idObj->getValue() == group) {
                        arr->removeObjectAtIndex(i);
                    }
                }
            }
        }
    });
    editorTable.set_function("getGroupsParentOf", [](GameObject* object, curengine engine, sol::this_state lua) {
        checkObjectExists(lua, object);

        auto output = sol::state_view(lua).create_table(object->m_groupCount);
        CCArrayExt<CCInteger*> parentGroups =
            static_cast<CCArray*>(engine->editor->m_editorLayer->m_parentGroupIDs->objectForKey(object->m_uniqueID));
        for (int i = 0; i < parentGroups.size(); i++) {
            output[i + 1] = parentGroups[i]->getValue();
        }
        return output;
    });
    editorTable.set_function("linkObjects", [](sol::lua_table objects, curengine engine) {
        CCArrayExt<GameObject*> array = CCArray::createWithCapacity(objects.size());
        for (int i = 1; i <= objects.size(); i++) {
            auto object = objects.raw_get<sol::optional<GameObject*>>(i);
            if (!object.has_value() || !gameObjectExists(object.value())) continue;
            array.push_back(object.value());
        }
        if (array.size() < 2) return;
        engine->editor->m_editorLayer->groupStickyObjects(array.inner());
    });
    editorTable.set_function("unlinkObjects", [](sol::lua_table objects, curengine engine) {
        CCArrayExt<GameObject*> array = CCArray::createWithCapacity(objects.size());
        for (int i = 1; i <= objects.size(); i++) {
            auto object = objects.raw_get<sol::optional<GameObject*>>(i);
            if (!object.has_value() || !gameObjectExists(object.value())) continue;
            array.push_back(object.value());
        }
        engine->editor->m_editorLayer->ungroupStickyObjects(array.inner());
    });
    editorTable.set_function("getAnyLinkedObjects", [](sol::lua_table objects, curengine engine, sol::this_state lua) {
        auto editorLayer = engine->editor->m_editorLayer;

        std::unordered_set<GameObject*> set;
        for (int i = 1; i <= objects.size(); i++) {
            auto object = objects.raw_get<sol::optional<GameObject*>>(i);
            if (!object.has_value() || !gameObjectExists(object.value())) continue;

            CCArrayExt<GameObject*> linkedObjects = static_cast<CCArray*>(editorLayer->m_linkedGroupDict->objectForKey(object.value()->m_linkedGroup));
            if (linkedObjects.inner() == nullptr) {
                set.insert(object.value());
            } else {
                set.insert(linkedObjects.begin(), linkedObjects.end());
            }
        }
        auto ret = sol::table::create(lua.lua_state(), set.size());
        for (int i = 1; GameObject* object : set) {
            ret[i] = wrapGameObject(lua, object);
            i++;
        }
        return ret;
    });
    editorTable.set_function("getLinkedObjects", [](sol::variadic_args args, GameObject* object, curengine engine, sol::this_state lua) {
        checkObjectExists(lua, object);
        auto editorLayer = engine->editor->m_editorLayer;
        CCArrayExt<GameObject*> linkedObjects = static_cast<CCArray*>(editorLayer->m_linkedGroupDict->objectForKey(object->m_linkedGroup));
        if (linkedObjects.inner() == nullptr) {
            return sol::table::create_with<int, sol::object>(lua.lua_state(), 1, args[0].as<sol::object>());
        }
        return wrapArrayOfGameObjects(lua, linkedObjects.inner());
    });
    log::debug("added editor properties 2");

    editorTable.set_function("linkKeyframes", [](sol::lua_table objects, curengine engine) {
        auto editorLayer = engine->editor->m_editorLayer;
        int keyframeGroup = editorLayer->m_keyframeGroup++;
        int keyframeIndex = 0;
        CCArrayExt<GameObject*> keyframes = CCArray::createWithCapacity(objects.size());
        for (int i = 1; i <= objects.size(); i++) {
            auto object = objects.raw_get<sol::optional<GameObject*>>(i);
            if (!object.has_value() || !gameObjectExists(object.value())) continue;

            auto keyframe = static_cast<KeyframeGameObject*>(object.value());
            if (!keyframe) continue;
            keyframe->m_keyframeGroup = keyframeGroup;
            keyframe->m_keyframeIndex = keyframeIndex++;
            keyframes.push_back(keyframe);
        }
        editorLayer->m_keyframeGroups->setObject(keyframes.inner(), keyframeGroup);
    });
    editorTable.set_function("getLinkedKeyframes", [](sol::variadic_args args, GameObject* object, curengine engine, sol::this_state lua) -> sol::table {
        checkObjectExists(lua, object);
        auto keyframe = static_cast<KeyframeGameObject*>(object);
        if (keyframe == nullptr) {
            luaL_error(lua, "object is not a subclass of KeyframeGameObject");
            return nullptr; //line should never execute
        }
        auto editorLayer = engine->editor->m_editorLayer;
        CCArrayExt<GameObject*> linkedKeyframes = static_cast<CCArray*>(editorLayer->m_keyframeGroups->objectForKey(keyframe->m_keyframeGroup));
        if (linkedKeyframes.inner() == nullptr) {
            return sol::table::create_with<int, sol::object>(lua.lua_state(), 1, args[0].as<sol::object>());
        }
        return wrapArrayOfGameObjects(lua, linkedKeyframes.inner());
    });
    editorTable.set_function("unlinkKeyframeGroup", [](int keyframeGroup, curengine engine) {
        auto editorLayer = engine->editor->m_editorLayer;
        auto keyframes = static_cast<CCArray*>(editorLayer->m_keyframeGroups->objectForKey(keyframeGroup));
        if (!keyframes) return;
        for (int i = 0; i < keyframes->count(); i++) {
            auto keyframe = static_cast<KeyframeGameObject*>(keyframes->objectAtIndex(i));
            keyframe->m_keyframeGroup = -1;
        }
        editorLayer->m_keyframeGroups->removeObjectForKey(keyframeGroup);
    });
    log::debug("added editor properties 3");

    editorTable.set_function("nextFreeColorChannel", [](curengine engine) {
        return engine->editor->m_editorLayer->getNextColorChannel();
    });
    editorTable.set_function("nextFreeGroupID", [](curengine engine) {
        return engine->editor->m_editorLayer->getNextFreeGroupID(std::unordered_set<int>());
    });
    editorTable.set_function("nextFreeItemID", [](curengine engine) {
        return engine->editor->m_editorLayer->getNextFreeItemID(std::unordered_set<int>());
    });
    editorTable.set_function("nextFreeGradientID", [](curengine engine) {
        return engine->editor->m_editorLayer->getNextFreeGradientID(std::unordered_set<int>());
    });
    editorTable.set_function("nextFreeAreaEffectID", [](curengine engine) {
        return engine->editor->m_editorLayer->getNextFreeAreaEffectID(std::unordered_set<int>());
    });

    editorTable.set_function("getObjectRect", [](GameObject* object, curengine engine, sol::this_state lua) {
        checkObjectExists(lua, object);
        //according to decompilation the last two parameters do nothing
        auto rect = engine->editor->m_editorLayer->getObjectRect(object, false, false);
        auto p1 = GPoint {rect.getMinX(), rect.getMinY() - 90};
        auto p2 = GPoint {rect.getMaxX(), rect.getMaxY() - 90};
        return std::tuple {p1, p2};
    });

    editorTable.set_function("getGridSize", [](curengine engine) {
        return getEditorGridSize(engine->editor);
    });

    // Diagnostic : toutes les valeurs de grille connues de l'éditeur.
    editorTable.set_function("getGridInfo", [](curengine engine, sol::this_state lua) {
        auto ui = engine->editor;
        auto info = sol::state_view(lua).create_table();

        float drawGrid = 0.0f;
        auto layer = ui->m_editorLayer;
        if (layer != nullptr && layer->m_drawGridLayer != nullptr) {
            drawGrid = layer->m_drawGridLayer->m_gridSize;
        }

        info["customEnabled"] = ui->m_customGridEnabled;
        info["customSize"] = ui->m_customGridSize;
        info["editorSize"] = ui->m_gridSize;
        info["drawGridSize"] = drawGrid;
        info["used"] = getEditorGridSize(ui);
        info["build"] = "grid-v3";

        if (auto external = getExternalGridInfo(ui)) {
            info["goodGridSizeX"] = external->sizeX;
            info["goodGridSizeY"] = external->sizeY;
            info["goodGridOffsetX"] = external->offsetX;
            info["goodGridOffsetY"] = external->offsetY;
        }
        return info;
    });

    // Grille active réellement affichée : { sizeX, sizeY, offsetX, offsetY, source }
    // source = "goodgrid" (Tinker / Good Grid) ou "native".
    editorTable.set_function("getActiveGrid", [](curengine engine, sol::this_state lua) {
        auto ui = engine->editor;
        auto grid = sol::state_view(lua).create_table();

        if (auto external = getExternalGridInfo(ui)) {
            grid["sizeX"] = external->sizeX;
            grid["sizeY"] = external->sizeY;
            grid["offsetX"] = external->offsetX;
            grid["offsetY"] = external->offsetY;
            grid["source"] = "goodgrid";
        } else {
            float native = getEditorGridSize(ui);
            grid["sizeX"] = native;
            grid["sizeY"] = native;
            grid["offsetX"] = 0.0f;
            grid["offsetY"] = 0.0f;
            grid["source"] = "native";
        }
        return grid;
    });
    // editorTable.set_function("setGridSize", [](float size, curengine engine) {
    //     engine->editor->m_editorLayer->m_drawGridLayer->m_gridSize = size;
    // });

    editorTable.set_function("getViewCenter", [](curengine engine) {
        return getEditorViewCenter(engine->editor);
    });
    editorTable.set_function("getViewGridCenter", [](curengine engine) {
        auto editor = engine->editor;

        auto viewCenter = getEditorViewCenter(editor);
        auto gridSize = getEditorGridSize(editor);
        return GPoint {
            (std::floor(viewCenter.x / gridSize) + 0.5) * gridSize,
            (std::floor(viewCenter.y / gridSize) + 0.5) * gridSize};
    });
    editorTable.set_function("setViewCenter", [](GPoint pos, curengine engine) {
        setEditorViewCenter(engine->editor, pos);
    });

    editorTable.set_function("getLayer", [](curengine engine) {
        return engine->editor->m_editorLayer->m_currentLayer;
    });
    editorTable.set_function("setLayer", [](short layer, curengine engine) {
        auto editor = engine->editor;

        if (layer < 0) layer = -1;
        editor->m_editorLayer->m_currentLayer = layer;
        //why is the function to update the editor layer text called "updateGroupIDLabel"?????
        editor->updateGroupIDLabel();
    });

    //sol::table gd = lua.create_table("gd");

    lua["editor"] = editorTable;

    //log::info("end editor setup");
}

static std::string lineTrim(const std::string& line) {
    return line.ends_with('\n') ? line.substr(0, line.size() - 1) : line;
}

void LuaEngine::sendToConsole(const std::string& text) {
    if (text.size() <= 0) return;
    if (text == "\n") {
        if (consoleLines.size() < 1 || consoleLines[consoleLines.size() - 1].ends_with('\n')) {
            consoleLines.push_back("\n");
            if (currentConsole) currentConsole->onConsoleLine(" ");
        } else {
            consoleLines[consoleLines.size() - 1].append("\n");
        }
        return;
    }

    std::vector<std::string> lines;
    int i = 0;
    while (i < text.size()) {
        for (int j = i; j < text.size(); j++) {
            if (text.at(j) == '\n') {
                lines.push_back(text.substr(i, j - i + 1));
                i = j + 1;
                goto next;
            }
        }
        lines.push_back(text.substr(i));
        break;
        next:
        continue;
    }
    //for (auto line : lines) {
    //    log::info("console write line {}", escapeString(line));
    //}
    //auto lastLine = lines[lines.size() - 1];
    //if (lastLine == "\n" || lastLine.size() <= 0) lines.erase(lines.end() - 1);

    if (consoleLines.size() < 1 || consoleLines[consoleLines.size() - 1].ends_with('\n')) {
        consoleLines.push_back(lines[0]);
        if (currentConsole) currentConsole->onConsoleLine(lineTrim(lines[0]));
    } else {
        consoleLines[consoleLines.size() - 1].append(lines[0]);
        if (currentConsole) currentConsole->onConsoleText(lineTrim(lines[0]));
    }
    for (auto l = lines.begin() + 1; l < lines.end(); l += 1) {
        consoleLines.push_back(*l);
        if (currentConsole) currentConsole->onConsoleLine(lineTrim(*l));
    }
}

static void luaStackDump(lua_State* L) {
    log::debug("stack dump:");
    for (int i = -lua_gettop(L); i < 0; i++) {
        if (lua_isfunction(L, i)) {
            lua_Debug d;
            lua_pushvalue(L, i);
            lua_getinfo(L, ">nS", &d);
            log::debug("{}: {} from {}", i, d.name ? d.name : "unknown", d.source ? d.source : "unknown");
        } else {
            size_t len;
            auto str = luaL_tolstring(L, i, &len);
            log::debug("{}: {}", i, std::string(str, len));
            lua_pop(L, 1);
        }
    }
    luaL_traceback(L, L, nullptr, 0);
    size_t len;
    auto tb = lua_tolstring(L, -1, &len);
    log::debug("{}", std::string(tb, len));
    lua_pop(L, 1);
}

void handleYield(LuaEngine* self, int numRets) {
    log::debug("yielded with {} values", numRets);
    lua_State* L = self->lua.lua_state();
    //lua_pop(L, numRets);
    if (self->executionStatus.type == YIELDING) {
        if (numRets > 0)
            log::warn("Lua state yielded to engine with more than zero values");
    } else {
        //for whatever reason the Lua script called coroutine.yield() at the top level
        self->executionStatus.type = YIELDING;
        self->executionStatus.yieldType = MANUAL;
    }
    self->updateExecutionStatus();
}
void luaPreemptionHook(lua_State* L, lua_Debug* debug) {
    {
        //log::debug("hit preemption hook");
        auto engine = LuaEngine::get(L);

        auto currentTime = std::chrono::high_resolution_clock::now();
        auto timeSinceResume = currentTime - engine->executionStatus.resumeTime;
        float msSinceResume = std::chrono::duration_cast<std::chrono::microseconds>(timeSinceResume).count() / 1000.0;

        float maxTime = Settings::luaMaxExecutionTime();
        //log::info("{} ms since resume out of {}", msSinceResume, maxTime);
        if (msSinceResume >= maxTime) {
            if (lua_isyieldable(L)) {
                engine->executionStatus.type = YIELDING;
                engine->executionStatus.yieldType = PREEMPTED;
                engine->updateExecutionStatus();
                //log::debug("preempting script");
                goto yield;
            } else if (float graceTime = Settings::luaUninterruptibleGraceTime(); msSinceResume >= graceTime) {
                //the script can't yield (maybe it is in a metamethod) and exhausted its grace time of uninterruptible execution
                //so instead just repeatedly throw errors to try to terminate the script as fast as possible
                //log::debug("terminating script");
                engine->executionStatus.type = TERMINATING_TIMEOUT;
                engine->updateExecutionStatus();
                lua_sethook(L, &luaPreemptionHook, LUA_MASKCOUNT, 1); //run the hook every 1 instructions
                goto kill;
            }
        }
        return;
    }
    //make sure all the C++ stuff is deallocated when we yield or error
    yield:
    lua_yield(L, 0);
    return;
    kill:
    //this is super hacky but it's the only way to make sure the hook doesn't call into Lua code
    //if there is an error handler present (e.g. from xpcall) lua_error will call it first
    //since any code called within a debug hook has debug hooks disabled, the Lua script escapes termination
    L->errfunc = 0;
    lua_pushstring(L, "script has been uninterruptible for too long");
    lua_error(L);
    return;
}
void updatePreemption(LuaEngine* self) {
    if (Settings::luaDisablePreemptionSystem()) return;
    lua_sethook(self->lua.lua_state(), &luaPreemptionHook, LUA_MASKCOUNT, Settings::luaInterruptResolution());
    self->executionStatus.resumeTime = std::chrono::high_resolution_clock::now();
}
void preRunSetup(LuaEngine* self) {
    self->consoleLines.clear();
}

void LuaEngine::onLuaWrite(const std::string& data) {
    //log::debug("output sent: {}", data);
    sendToConsole(data);
}

static bool isTerminating(ScriptExecutionStatus status) {
    return status.type == TERMINATING_TIMEOUT || status.type == TERMINATING_CANCELED;
}
static std::string terminationMessage(ScriptExecutionType type) {
    switch (type) {
        case TERMINATING_TIMEOUT:
            return "Script reached its limit of uninterruptible execution time"s;
        case TERMINATING_CANCELED:
            return "Script execution was canceled"s;
        default: return "(invalid termination message)";
    }
}

void LuaEngine::updateExecutionStatus() const {
    if (executionStatus.asyncData.isAsync && executionStatus.asyncData.task)
        executionStatus.asyncData.task->postProgress(&executionStatus);
}

void LuaEngine::update(float dt) {
    if (executionStatus.type == YIELDING && executionStatus.yieldType == SLEEPING)
        executionStatus.yieldData.remainingSleepDuration -= dt;
    tryResume();
}
void LuaEngine::tryResume() {
    //if there is definitely no script running, don't bother trying to get the lock
    if (!fastIsExecuting) return;
    if (!tryLock()) return;

    lua_State* L = lua.lua_state();
    if (executionStatus.asyncData.isAsync && executionStatus.asyncData.task && executionStatus.asyncData.task->isCancelled) {
        executionStatus.asyncData.task->postResult({SCRIPT_CANCELED});

        lua_settop(L, 0);
        executionStatus.type = STOPPED;
        fastIsExecuting = false;
        updateExecutionStatus();
        executionStatus.asyncData.isAsync = false;

        stateSetup();

        unlock();
        return;
    }

    if (executionStatus.type == YIELDING) {
        //log::info("try resume script, yield type is {}", static_cast<int>(executionStatus.yieldType));
        bool shouldResume = true;
        switch (executionStatus.yieldType) {
            case SLEEPING:
                shouldResume = executionStatus.yieldData.remainingSleepDuration <= 0;
                break;
            case WAITING_FOR_CONSOLE_NEWLINE:
                shouldResume = false;
                if (luaInBufferMutex.try_lock()) {
                    shouldResume = luaInBufferNewlineWritten;
                    luaInBufferMutex.unlock();
                }
                break;
            case WAITING_FOR_CONSOLE_CHARACTERS:
                shouldResume = false;
                if (luaInBufferMutex.try_lock()) {
                    shouldResume = luaInBufferPendingCharacters == 0;
                    luaInBufferMutex.unlock();
                }
                break;
            case PREEMPTED:
            case MANUAL:
                shouldResume = true;
                break;
        }
        if (shouldResume) {
            log::debug("shouldResume is {}", shouldResume);

            int nRets;
            executionStatus.type = RUNNING;
            fastIsExecuting = true;
            updateExecutionStatus();
            updatePreemption(this);
            //engine always resumes with no args
            //and since this is the top level the resume is not from any other coroutine so it is nullptr
            //log::debug("resuming now");
            //luaStackDump(L);
            int status = lua_resume(L, nullptr, 0, &nRets);
            //luaStackDump(L);
            bool terminated = isTerminating(executionStatus);
            if (terminated || status != LUA_YIELD) {
                ScriptResult ret;
                if (!terminated) switch (status) {
                    case LUA_ERRRUN:
                    case LUA_ERRMEM:
                    case LUA_ERRGCMM:
                    case LUA_ERRERR:
                    case LUA_ERRFILE: //no idea how it would be ERRFILE or ERRSYNTAX but whatever
                    case LUA_ERRSYNTAX: {
                        size_t len;
                        const char* str = lua_tolstring(L, -1, &len);
                        ret = {LUA_RUN_ERROR, std::string(str, len)};
                        break;
                    }
                    case LUA_OK:
                        ret = {OK};
                        break;
                    default:
                        ret = {LUA_RUN_ERROR, "bad status"};
                        break;
                } else {
                    ret = {LUA_RUN_ERROR, terminationMessage(executionStatus.type)};
                }
                lua_settop(L, 0);
                executionStatus.type = STOPPED;
                executionStatus.asyncData.isAsync = false;
                updateExecutionStatus();
                fastIsExecuting = false;

                executionStatus.asyncData.task->postResult(ret);

                stateSetup();
            } else {
                handleYield(this, nRets);
            }
        }
    }

    unlock();
}


LuaEngine* LuaEngine::get() {
    if (!instance) {
        instance = new LuaEngine();
        instance->init();
    }
    return instance;
}
LuaEngine* LuaEngine::get(lua_State* lua) {
    return *static_cast<LuaEngine**>(lua_getextraspace(lua));
}

bool LuaEngine::isInitialized() {
    return instance != nullptr;
}

const ScriptExecutionStatus& LuaEngine::getStatus() {
    return executionStatus;
}
bool LuaEngine::fastGetIsExecuting() {
    return fastIsExecuting;
}

void LuaEngine::sendInputString(const std::string& input) {
    log::debug("input sent: {}", input);
    sendToConsole(input);
    {
        std::lock_guard lock(luaInBufferMutex);

        if (input.contains('\n'))
            luaInBufferNewlineWritten = true;
        if (luaInBufferPendingCharacters > input.size()) {
            luaInBufferPendingCharacters -= input.size();
        } else luaInBufferPendingCharacters = 0;
        luaInBuffer.write(input);
    }
}
std::vector<std::string>& LuaEngine::getLines() {
    return consoleLines;
}
ScriptSelectorPopup* LuaEngine::getCurrentConsole() const {
    return currentConsole.data();
}
bool LuaEngine::isAsynchronous() const {
    return executionStatus.asyncData.isAsync;
}


void LuaEngine::registerConsole(ScriptSelectorPopup* console) {
    currentConsole = console;
}
void LuaEngine::unregisterConsole(ScriptSelectorPopup* console) {
    if (currentConsole == console)
        currentConsole = nullptr;
}
void LuaEngine::updateScriptStatusForConsole() const {
    if (currentConsole) currentConsole->updateScriptStatus(true);
}

bool LuaEngine::tryLock() {
    bool success = !lockFlag.test_and_set(std::memory_order_acquire);
    //if the flag was already set, that means some other thread holds the lock already
    //so the lock operation is a fail
    log::debug("{}", success ? "engine locked" : "engine lock failed");
    return success;
}
void LuaEngine::unlock() {
    lockFlag.clear(std::memory_order_release);
    lockFlag.notify_all();
    log::debug("engine unlocked");
}

void LuaEngine::forceReset() {
    bool locked = tryLock();
    if (!locked) log::warn("Resetting Lua state while the engine is locked");

    currentConsole = nullptr;

    if (executionStatus.type != STOPPED) {
        lua_settop(lua.lua_state(), 0);
        executionStatus.type = STOPPED;

        if (executionStatus.asyncData.isAsync && executionStatus.asyncData.task)
            executionStatus.asyncData.task->postResult({SCRIPT_CANCELED});

        updateExecutionStatus();
        fastIsExecuting = false;
        executionStatus.asyncData.isAsync = false;

        //stateSetup();
        stateDestroy();
    }

    if (locked) unlock();
}

sol::state& LuaEngine::state() {
    return lua;
}
ScriptResult LuaEngine::execute(EditorUI* editor, const std::string& code, const std::string& name) {
    log::debug("executing script {}", name);
    if (!tryLock())
        return ScriptResult {ENGINE_LOCKED};
    if (executionStatus.type != STOPPED) {
        unlock();
        return ScriptResult {ENGINE_IN_USE};
    }

    stateSetup();
    editorSetup(editor);
    log::debug("editor setup complete");

    ScriptResult ret;

    {
        auto compile = lua.load(code, "="s + name, sol::load_mode::text);
        if (!compile.valid()) {
            auto err = sol::stack::get<std::string>(compile.lua_state(), compile.stack_index());
            ret = ScriptResult {LUA_COMPILE_ERROR, err};
            goto unlock; //no need to reset state as it has not been used
        }
        log::debug("compiled");
        auto func = compile.get<sol::protected_function>();

        executionStatus.scriptName = name;
        executionStatus.asyncData.isAsync = false;
        executionStatus.type = RUNNING;
        fastIsExecuting = true;
        updateExecutionStatus();
        preRunSetup(this);
        updatePreemption(this);
        log::debug("executing now");
        //luaStackDump(lua.lua_state());
        auto result = func();
        //luaStackDump(lua.lua_state());
        bool terminated = isTerminating(executionStatus);
        fastIsExecuting = false;
        executionStatus.type = STOPPED;
        updateExecutionStatus();
        if (!result.valid() || terminated) {
            std::string err;
            if (!terminated) {
                err = sol::stack::get<std::string>(result.lua_state(), result.stack_index());
            } else {
                err = terminationMessage(executionStatus.type);
            }
            ret = ScriptResult {LUA_RUN_ERROR, err};
            goto cleanup;
        }
        log::debug("execution finished");
        ret = ScriptResult {OK};
        //fall through to cleanup
    }

    cleanup:
    //reset environment and clear reference to editor
    stateDestroy();
    log::debug("state cleared");
    unlock:
    unlock();
    return ret;
}
static int errorHandlingWrapper(lua_State* L) {
    int nArgs = lua_gettop(L);
    //error handling function
    lua_pushcfunction(L, [](lua_State* L) -> int {
        luaL_tolstring(L, 1, nullptr);
        pushConstantString<"\n">(L);
        luaL_traceback(L, L, nullptr, 1);
        lua_concat(L, 3);
        return 1;
    });
    lua_pushvalue(L, lua_upvalueindex(1)); //function to call
    lua_rotate(L, 1, 2); //rotate by 2 so the above values go to the bottom of the stack
    constexpr lua_KFunction cont = [](lua_State* L, int status, lua_KContext ctx) -> int {
        if (status == LUA_OK || status == LUA_YIELD) {
            return lua_gettop(L);
        } else {
            return lua_error(L);
        }
    };
    return cont(L, lua_pcallk(L, nArgs, LUA_MULTRET, 1, 0, cont), 0);
}
std::shared_ptr<ScriptTask> LuaEngine::executeAsync(EditorUI* newEditor, const std::string& code, const std::string& name, int flag) {
    log::debug("executing script {} async", name);
    if (!tryLock())
        return ScriptTask::create(ScriptTask::immediate({ENGINE_LOCKED}));
    if (executionStatus.type != STOPPED) {
        unlock();
        return ScriptTask::create(ScriptTask::immediate({ENGINE_IN_USE}));
    }

    stateSetup();
    editorSetup(newEditor);
    log::debug("editor setup complete");

    std::shared_ptr<ScriptTask> ret;

    lua_State* L = lua.lua_state();
    {
        //auto thread = sol::thread::create(lua.lua_state());
        lua_settop(L, 0);
        auto chunkName = "="s + name;
        int loadStatus = luaL_loadbufferx(L, code.data(), code.size(), chunkName.c_str(), "t");
        if (loadStatus != LUA_OK) {
            size_t len;
            auto err = lua_tolstring(L, -1, &len);
            ret = ScriptTask::create(ScriptTask::immediate({LUA_COMPILE_ERROR, std::string(err)}));
            goto unlock; //no need to reset state as it has not been used
        }
        log::debug("compiled");
        lua_pushcclosure(L, &errorHandlingWrapper, 1);

        executionStatus.scriptName = name;
        executionStatus.flag = flag;
        executionStatus.asyncData.isAsync = true;
        executionStatus.type = RUNNING;
        fastIsExecuting = true;
        updateExecutionStatus();
        preRunSetup(this);
        updatePreemption(this);
        log::debug("executing now");
        //luaStackDump(L);
        int numRets;
        int runStatus = lua_resume(L, nullptr, 0, &numRets);
        //luaStackDump(L);
        updateExecutionStatus();
        bool terminated = isTerminating(executionStatus);
        if (runStatus == LUA_YIELD && !terminated) {
            //sol::stack::push(lua.lua_state(), result);
            //for some reason it thinks it yielded every value on the stack
            //just make it 0 idk
            handleYield(this, 0);

            //auto [task, postResult, postProgress, isCancelled] =
            //    ScriptTask::spawn(std::string("async script: " + name));
            auto task = std::make_shared<ScriptTask>();
            executionStatus.asyncData.task = task;
            ret = task;
            goto unlock; //script is still running, do not reset the state
        } else if (runStatus == LUA_OK && !terminated) {
            //script returned without yielding
            ret = ScriptTask::create(ScriptTask::immediate({OK}));
            goto immediateFinish;
        } else {
            std::string err;
            if (!terminated) {
                size_t len;
                auto errStr = lua_tolstring(L, -1, &len);
                err = std::string(errStr, len);
            } else {
                err = terminationMessage(executionStatus.type);
            }
            ret = ScriptTask::create(ScriptTask::immediate({LUA_RUN_ERROR, err}));
            goto immediateFinish;
        }
    }

    immediateFinish:
    executionStatus.type = STOPPED;
    executionStatus.asyncData.isAsync = false;
    fastIsExecuting = false;
    updateExecutionStatus();
    //reset environment and clear reference to editor
    stateDestroy();
    log::debug("state cleared");

    unlock:
    unlock();
    return std::move(ret);
}
