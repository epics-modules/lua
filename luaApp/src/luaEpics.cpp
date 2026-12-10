#include <string>
#include <cstring>
#include <sstream>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <vector>
#include <map>
#include <set>

#if defined(__vxworks) || defined(vxWorks)
	#include <symLib.h>
	#include <sysSymTbl.h>
#endif

/*
 * Lightweight, readable-file existence probe. luaLocateFile may test
 * many candidate paths before finding a hit; using std::ifstream for
 * each test issues several syscalls per candidate (open + fstat + ...),
 * which is painfully slow over high-latency filesystems such as RTEMS
 * NFS. access()/_access() answers the same question in a single call.
 */
#ifdef _WIN32
	#include <io.h>
	#define LUA_FILE_READABLE(p) (_access((p), 4) == 0)   /* 4 == R_OK */
#else
	#include <unistd.h>
	#define LUA_FILE_READABLE(p) (access((p), R_OK) == 0)
#endif

#include <macLib.h>
#include <iocsh.h>
#include <errlog.h>
#include <epicsStdio.h>
#include <epicsFindSymbol.h>
#include <epicsMutex.h>
#include <epicsGuard.h>
#include <epicsExport.h>

#define epicsExportSharedSymbols
#include "luaEpics.h"
#include "luaShell.h"


/* Names are stored as owned std::strings, not raw const char*, so the
 * registry does not depend on the caller keeping the name pointer alive
 * (avoids a dangling-pointer hazard for non-static names). */
typedef std::vector<std::pair<std::string, lua_CFunction> >::iterator reg_iter;

static std::vector<std::pair<std::string, lua_CFunction> > registered_libs;
static std::vector<std::pair<std::string, lua_CFunction> > registered_funcs;

/*
 * Path registry (single source of truth for both luaLocateFile and,
 * via rebuildPaths, package.path/cpath). Two ordered segments, always
 * searched env_paths first then registered_paths:
 *   env_paths        - directories ingested from LUA_SCRIPT_PATH
 *   registered_paths - directories added via luaAddPath / luaAddModule
 * Both are deduped. Guarded by registryMutex.
 */
static std::vector<std::string> env_paths;
static std::vector<std::string> registered_paths;

static std::map<std::string, lua_State*> named_states;
static std::map<lua_State*, int> state_refcounts;

/*
 * Per-state recursive mutex, keyed by lua_State*. The lifetime tracks
 * the state's reference count: created in luaCreateState, destroyed in
 * luaStateUnref when the state is closed. Guarded by refcountMutex,
 * which is held for the same create/destroy lifetime events.
 */
static std::map<lua_State*, epicsMutex*> state_mutexes;

static epicsMutex registryMutex;
static epicsMutex namedStatesMutex;
static epicsMutex refcountMutex;

/* mark in error messages for incomplete statements (from the standard
 * Lua interpreter); used by luaIncomplete below. */
#define EOFMARK		"<eof>"
#define marklen		(sizeof(EOFMARK)/sizeof(char) - 1)

/*
 * Line-compilation helpers shared by the shell and the luascript
 * record. Lifted verbatim from the standard Lua interpreter (lua.c).
 */
epicsShareFunc int luaAddReturn(lua_State* L)
{
	int status;
	size_t len; const char *line;
	lua_pushliteral(L, "return ");
	lua_pushvalue(L, -2);  /* duplicate line */
	lua_concat(L, 2);  /* new line is "return ..." */
	line = lua_tolstring(L, -1, &len);

	if ((status = luaL_loadbuffer(L, line, len, "=stdin")) == LUA_OK)
	{
		lua_remove(L, -3);  /* remove original line */
	}
	else
	{
		lua_pop(L, 2);  /* remove result from 'luaL_loadbuffer' and new line */
	}

	return status;
}

epicsShareFunc int luaIncomplete(lua_State* L, int status)
{
	if (status == LUA_ERRSYNTAX)
	{
		size_t lmsg;
		const char *msg = lua_tolstring(L, -1, &lmsg);

		if (lmsg >= marklen && strcmp(msg + lmsg - marklen, EOFMARK) == 0)
		{
			lua_pop(L, 1);
			return 1;
		}
	}

	return 0;
}

/* Forward declaration: defined in path management section below */
static void rebuildPaths(lua_State* state);

static FILE* temp_help = tmpfile();

/* Hook Routines */

epicsShareDef LUA_LIBRARY_LOAD_HOOK_ROUTINE luaLoadLibraryHook = NULL;
epicsShareDef LUA_FUNCTION_LOAD_HOOK_ROUTINE luaLoadFunctionHook = NULL;


/*
 * Emit a one-time-per-name deprecation warning naming the replacement.
 * Deprecated aliases (across the C API, iocsh commands, and Lua
 * globals) call this on use; it warns at most once per process for
 * each old name so existing IOCs keep working without log spam.
 */
static epicsMutex deprecatedMutex;
static std::set<std::string> warned_deprecated;

epicsShareFunc void luaDeprecated(const char* old_name, const char* replacement)
{
	if (! old_name)    { return; }

	{
		epicsGuard<epicsMutex> guard(deprecatedMutex);

		if (warned_deprecated.find(old_name) != warned_deprecated.end())    { return; }

		warned_deprecated.insert(old_name);
	}

	errlogPrintf("lua: '%s' is deprecated; use '%s'\n",
	             old_name, replacement ? replacement : "the canonical function");
}

/*
 * Ingest the current value of LUA_SCRIPT_PATH into the env_paths
 * segment of the path registry. Colon-separated directories are added
 * in order; duplicates (already present in env_paths) are skipped, so
 * this is safe to call on every resolution. Runtime appends to
 * LUA_SCRIPT_PATH (e.g. via epicsEnvSet) become visible to both
 * luaLocateFile and require() the next time this runs.
 *
 * ingestScriptPathLocked: caller MUST already hold registryMutex.
 * ingestScriptPath:       takes registryMutex itself; caller must NOT
 *                         hold it.
 */
static void ingestScriptPathLocked()
{
	char* env_path = std::getenv("LUA_SCRIPT_PATH");

	#if defined(__vxworks) || defined(vxWorks)
	/* For compatibility reasons look for global symbols */
	if (!env_path)
	{
		char* symbol;
		SYM_TYPE type;

		if (symFindByName(sysSymTbl, "LUA_SCRIPT_PATH", &symbol, &type) == OK)
		{
			env_path = *(char**) symbol;
		}
	}
	#endif

	if (! env_path)    { return; }

	std::stringstream path;
	path << env_path;

	std::string segment;
	while (std::getline(path, segment, ':'))
	{
		if (segment.empty())    { continue; }

		bool found = false;
		for (size_t i = 0; i < env_paths.size(); i++)
		{
			if (env_paths[i] == segment)    { found = true; break; }
		}

		if (! found)    { env_paths.push_back(segment); }
	}
}

static void ingestScriptPath()
{
	epicsGuard<epicsMutex> guard(registryMutex);
	ingestScriptPathLocked();
}

/*
 * Attempts to find a given filename in the path registry. Search
 * order: absolute path, then LUA_SCRIPT_PATH directories (env_paths),
 * then luaAddPath directories (registered_paths), then the current
 * directory. LUA_SCRIPT_PATH is re-ingested on every call so runtime
 * changes take effect.
 */
epicsShareFunc std::string luaLocateFile(std::string filename)
{
	if (filename.empty())    { return std::string(""); }

	/* Check if the filename is an absolute path */
	if (filename.at(0) == '/' && LUA_FILE_READABLE(filename.c_str()))    { return filename; }

	/* Pick up any current/appended LUA_SCRIPT_PATH directories. */
	ingestScriptPath();

	/* Search the registry: env_paths first, then registered_paths. */
	{
		epicsGuard<epicsMutex> guard(registryMutex);

		for (size_t i = 0; i < env_paths.size(); i++)
		{
			std::string fullpath = env_paths[i] + "/" + filename;
			if (LUA_FILE_READABLE(fullpath.c_str()))    { return fullpath; }
		}

		for (size_t i = 0; i < registered_paths.size(); i++)
		{
			std::string fullpath = registered_paths[i] + "/" + filename;
			if (LUA_FILE_READABLE(fullpath.c_str()))    { return fullpath; }
		}
	}

	/* Search current directory */
	{
		std::string fullpath = std::string("./") + filename;
		if (LUA_FILE_READABLE(fullpath.c_str()))    { return fullpath; }
	}

	return "";
}


/*
 * Finds the given file, loads it as bytecode, and runs it. Returns
 * any erros that occur in this process.
 */
epicsShareFunc int luaLoadScript(lua_State* state, const char* script_file)
{
	std::string found = luaLocateFile(std::string(script_file));

	if (found.empty())    { return -1; }

	int status = luaL_loadfile(state, found.c_str());

	if (status)    { return status; }

	/* Run the script so that functions are in the global state */
	return lua_pcall(state, 0, 0, 0);

}


/*
 * Helper wrapper around luaL_loadstring that returns an error on
 * an empty string rather than a success code. Cleans up some
 * other code so that it doesn't have to check for empty strings.
 */
epicsShareFunc int luaLoadString(lua_State* state, const char* lua_code)
{
	if (!lua_code || lua_code[0] == '\0')    { return -1; }

	return luaL_loadstring(state, lua_code);
}


/*
 * Converts a string into a lua value and pushes it to the stack.
 * Runs the string in a sandbox environment and parses the output
 * type to determine what to push to the stack. Any values that aren't
 * recognized or aren't parsed as a number, string, or boolean are
 * treated like strings in order to allow for unquoted strings.
 */
static void strtolua(lua_State* state, std::string text)
{
	size_t trim_front = text.find_first_not_of(" \t\r\n");

	/* Empty or all-whitespace token: push an empty string. This keeps
	 * the pushed-value count consistent with the number of parsed
	 * fields (luaLoadParams uses that count as the pcall arg count) and
	 * avoids substr(npos, ...) throwing std::out_of_range. */
	if (trim_front == std::string::npos)
	{
		lua_pushstring(state, "");
		return;
	}

	size_t trim_back = text.find_last_not_of(" \t\r\n");

	text = text.substr(trim_front, trim_back - trim_front + 1);

	std::stringstream convert;
	convert << "return " << text;

	lua_State* sandbox = luaL_newstate();

	/* Out of memory: fall back to treating the token as a plain string. */
	if (sandbox == NULL)
	{
		lua_pushstring(state, text.c_str());
		return;
	}

	int err = luaL_dostring(sandbox, convert.str().c_str());

	int type = lua_type(sandbox, -1);

	if      (err)                  { lua_pushstring(state, text.c_str()); }
	else if (type == LUA_TNUMBER)  { lua_pushnumber(state, lua_tonumber(sandbox, -1)); }
	else if (type == LUA_TSTRING)  { lua_pushstring(state, lua_tostring(sandbox, -1)); }
	else if (type == LUA_TBOOLEAN) { lua_pushboolean(state, lua_toboolean(sandbox, -1)); }
	else                           { lua_pushstring(state, text.c_str()); }

	lua_close(sandbox);
}


/*
 * Split a string on TOP-LEVEL commas, i.e. commas that are not inside
 * a quoted string ("..." or '...') or inside parentheses/brackets/
 * braces. Appends each field (including empty fields, so "1,,3" yields
 * three fields) to 'out'. A NULL input yields no fields.
 *
 * Escapes: a backslash inside a quoted string escapes the next
 * character (so "a\",b" is a single field containing a",b). Nesting
 * of (), [], {} is tracked by depth so commas inside nested calls or
 * tables like g(1,2) or {1,2} stay within one field.
 */
static void splitTopLevel(const char* text, std::vector<std::string>& out)
{
	if (! text)    { return; }

	std::string current;
	int depth = 0;
	char quote = '\0';   /* current quote char, or '\0' if not in a quote */

	for (const char* p = text; *p; p++)
	{
		char c = *p;

		if (quote)
		{
			current += c;

			if (c == '\\' && *(p + 1))
			{
				/* keep the escaped char verbatim */
				current += *(++p);
			}
			else if (c == quote)
			{
				quote = '\0';
			}

			continue;
		}

		switch (c)
		{
			case '"':
			case '\'':
				quote = c;
				current += c;
				break;

			case '(':
			case '[':
			case '{':
				depth += 1;
				current += c;
				break;

			case ')':
			case ']':
			case '}':
				if (depth > 0)    { depth -= 1; }
				current += c;
				break;

			case ',':
				if (depth == 0)
				{
					out.push_back(current);
					current.clear();
				}
				else
				{
					current += c;
				}
				break;

			default:
				current += c;
				break;
		}
	}

	out.push_back(current);
}


/*
 * Takes a set of comma-separated values, parses them, and pushes
 * the equivalent lua values to the stack. Returns the number of
 * values in the list. Useful for allowing epics strings to contain
 * text that looks like a function call.
 *
 * Splitting is done on top-level commas only (see splitTopLevel), so
 * commas inside quotes or nested parens/brackets/braces stay within a
 * single value. Empty and whitespace-only tokens are preserved (they
 * still count toward the returned parameter count); each token is
 * type-coerced by strtolua.
 */
epicsShareFunc int luaLoadParams(lua_State* state, const char* param_list)
{
	if (! param_list)    { return 0; }

	/* Preserve prior behavior: an empty string yields zero params
	 * (std::getline gave no fields), whereas "a,," yields fields. */
	if (param_list[0] == '\0')    { return 0; }

	std::vector<std::string> fields;
	splitTopLevel(param_list, fields);

	/* std::getline (the previous implementation) did not emit a trailing
	 * empty field for a string ending in a top-level comma: "1," gave
	 * one field, "," gave one, "a,b," gave two. splitTopLevel always
	 * emits the trailing field, so drop one trailing empty field when
	 * the input ended with a top-level comma, to preserve the exact
	 * parameter count of existing INP/OUT strings. */
	if (fields.size() > 1 && fields.back().empty())
	{
		fields.pop_back();
	}

	for (size_t i = 0; i < fields.size(); i++)
	{
		strtolua(state, fields[i]);
	}

	return (int) fields.size();
}


/*
 * Parse a comma-separated "key=value,key=value" definition string
 * into a fresh Lua table, which is left on top of the stack. Values
 * are type-coerced with strtolua (so "true" -> boolean, "5" -> number,
 * etc.), giving macros and options a single, shared set of parsing
 * and coercion rules. A NULL or empty def_list leaves an empty table.
 *
 * This is the shared front-half of luaLoadMacros (which additionally
 * installs the table as a scope) and the option parser (which reads
 * named keys back out of the table).
 */
static void parseDefsToTable(lua_State* state, const char* def_list)
{
	lua_newtable(state);

	if (! def_list)    { return; }

	char** pairs;

	macParseDefns(NULL, def_list, &pairs);

	char** original_pairs = pairs;

	for ( ; pairs && pairs[0]; pairs += 2)
	{
		std::string param(pairs[1]);

		strtolua(state, param);

		lua_setfield(state, -2, pairs[0]);
	}

	free(original_pairs);
}


/*
 * Takes a set of comma-separated macro definitions in the form of
 * key-value pairs. Adds a scope of global variables according to
 * the keys parsed. Variables can be popped off with luaPopScope
 */
epicsShareFunc void luaLoadMacros(lua_State* state, const char* macro_list)
{
	if (macro_list)
	{
		parseDefsToTable(state, macro_list);

		lua_pushvalue(state, -1);
		lua_setfield(state, -2, "__index");
		luaPushScope(state);
	}
}


/*
 * Parse an options string ("key=value,key=value") into a table left
 * on top of the stack, using the same parsing/coercion rules as
 * macros (parseDefsToTable). Unlike luaLoadMacros, the table is NOT
 * installed as a scope: options are execution-control flags read out
 * by the C caller (e.g. luaOptionBool), not variables injected into
 * the running script.
 *
 * The caller owns the table and must pop it (lua_pop(state, 1)) when
 * done. A NULL/empty option_list yields an empty table.
 */
epicsShareFunc void luaParseOptions(lua_State* state, const char* option_list)
{
	parseDefsToTable(state, option_list);
}


/*
 * Read a boolean option named 'key' from the options table at the
 * given (absolute or positive) stack index. Returns default_value if
 * the key is absent. A value is true when it is a Lua boolean true,
 * a non-zero number, or a string that is neither "false", "0", "no",
 * nor "off" (case-insensitive). This keeps the string form used on
 * the iocsh surface ("async=true") consistent with the Lua boolean
 * form ({async=true}).
 */
epicsShareFunc int luaOptionBool(lua_State* state, int index, const char* key, int default_value)
{
	lua_getfield(state, index, key);

	int result = default_value;

	if (! lua_isnil(state, -1))
	{
		int type = lua_type(state, -1);

		if      (type == LUA_TBOOLEAN) { result = lua_toboolean(state, -1); }
		else if (type == LUA_TNUMBER)  { result = (lua_tonumber(state, -1) != 0); }
		else if (type == LUA_TSTRING)
		{
			std::string val(lua_tostring(state, -1));

			for (size_t i = 0; i < val.size(); i++)    { val[i] = (char) tolower((unsigned char) val[i]); }

			result = ! (val == "false" || val == "0" || val == "no" || val == "off" || val.empty());
		}
		else
		{
			/* Any other type present counts as "set" -> true. */
			result = 1;
		}
	}

	lua_pop(state, 1);

	return result;
}


/**
 * Attempts to load a given library name using the 'require' function
 */

epicsShareFunc int luaLoadLibrary(lua_State* state, const char* lib_name)
{
	lua_getglobal(state, "require");
	lua_pushstring(state, lib_name);
	int status = lua_pcall(state, 1, 1, 0);
	
	if (status == LUA_OK)    { lua_setglobal(state, lib_name); }
	else                     { lua_pop(state, 1); }
	
	return status;
}


/*
 * Assumes that there is a table with a defined __index field
 * at the top of the stack. Creates a scope of global variables
 * that can be removed with luaPopScope.
 */
epicsShareFunc void luaPushScope(lua_State* state)
{
	lua_getglobal(state, "_G");

	/*
	 * If there's an existing scope, push it down
	 * as the metatable of the table being added.
	 */
	if( lua_getmetatable(state, -1) )
	{
		lua_setmetatable(state, -3);
	}

	lua_pushvalue(state, -2);
	lua_setmetatable(state, -2);
	lua_pop(state, 2);
}

epicsShareFunc void luaPopScope(lua_State* state)
{
	lua_getglobal(state, "_G");                 /* stack: [_G] */

	if (!lua_getmetatable(state, -1))           /* stack: [_G, mt] or [_G] */
	{
		lua_pop(state, 1);                      /* no scope to pop */
		return;
	}

	if (lua_getmetatable(state, -1))            /* stack: [_G, mt, parent_mt] */
	{
		lua_setmetatable(state, -3);            /* _G.metatable = parent_mt */
	}
	else                                        /* stack: [_G, mt] */
	{
		lua_pushnil(state);                     /* stack: [_G, mt, nil] */
		lua_setmetatable(state, -3);            /* _G.metatable = nil (clear scope) */
	}

	lua_pop(state, 2);                          /* pop mt + _G */
}


/*
 * Converts a Lua table at the given stack index to a comma-separated
 * "key=value,key=value" macro string suitable for dbLoadRecords,
 * luaSpawn, luash, etc. Only string keys are included.
 */
epicsShareFunc std::string luaMacrosFromTable(lua_State* state, int index)
{
	std::string result;

	lua_pushnil(state);
	while (lua_next(state, index))
	{
		if (lua_type(state, -2) == LUA_TSTRING)
		{
			const char* key = lua_tostring(state, -2);

			/* Duplicate the value before converting -- lua_tostring on a
			 * non-string value modifies it in-place, which corrupts lua_next */
			lua_pushvalue(state, -1);
			const char* val = NULL;
			switch (lua_type(state, -1))
			{
				case LUA_TBOOLEAN:
					val = lua_toboolean(state, -1) ? "true" : "false";
					break;
				case LUA_TNUMBER:
				case LUA_TSTRING:
					val = lua_tostring(state, -1);
					break;
				default:
					break;
			}

			if (val)
			{
				if (!result.empty())    { result += ","; }
				result += std::string(key) + "=" + std::string(val);
			}

			lua_pop(state, 1);
		}
		lua_pop(state, 1);
	}

	return result;
}


/*
 * Takes a library name and a function that pushes a table of functions to the stack.
 * When a library is called to be included in a lua script, the name is attempted to
 * be matched against the given library name. Used to allow libraries to be registered
 * during the ioc registrar calls.
 */
epicsShareFunc void luaRegisterLibrary(const char* library_name, lua_CFunction library_func)
{
	epicsGuard<epicsMutex> guard(registryMutex);

	std::pair<std::string, lua_CFunction> temp(library_name, library_func);

	registered_libs.push_back(temp);

	if (luaLoadLibraryHook)    { luaLoadLibraryHook(library_name, library_func); }
}


/*
 * Binds a given lua function to the given name in every state created with the
 * luaCreateState function.
 */
epicsShareFunc void luaRegisterFunction(const char* function_name, lua_CFunction function)
{
	epicsGuard<epicsMutex> guard(registryMutex);

	std::pair<std::string, lua_CFunction> temp(function_name, function);

	registered_funcs.push_back(temp);

	if (luaLoadFunctionHook)    { luaLoadFunctionHook(function_name, function); }
}


/*
 * Fallback searcher for libraries registered after the Lua state was
 * created. This handles the case where a state is created early
 * (e.g., the "shell" state in luashMain) before the IOC registrars
 * have fired. When require() is called later, the preload table may
 * be missing libraries that were registered in the meantime.
 */
static int luaCheckRegistered(lua_State* state)
{
	epicsGuard<epicsMutex> guard(registryMutex);

	std::string libname(lua_tostring(state, 1));

	for (reg_iter index = registered_libs.begin(); index != registered_libs.end(); index++)
	{
		if (libname == index->first)
		{
			/* Cache in package.preload for future calls */
			luaL_getsubtable(state, LUA_REGISTRYINDEX, LUA_PRELOAD_TABLE);
			lua_pushcfunction(state, index->second);
			lua_setfield(state, -2, index->first.c_str());
			lua_pop(state, 1);

			lua_pushcfunction(state, index->second);
			lua_pushnil(state);
			return 2;
		}
	}

	std::stringstream funcname;
	funcname << "\n\tno library registered '" << libname << "'";
	lua_pushstring(state, funcname.str().c_str());
	return 1;
}


/*
 * Called on every state created with luaCreateState. Adds registered
 * libraries to package.preload so they are found by require(), and
 * adds a fallback searcher for libraries registered after state
 * creation. Also registers all standalone functions as globals.
 */
epicsShareFunc void luaLoadRegistered(lua_State* state)
{
	epicsGuard<epicsMutex> guard(registryMutex);

	/* Populate package.preload with currently registered libs */
	luaL_getsubtable(state, LUA_REGISTRYINDEX, LUA_PRELOAD_TABLE);

	for (reg_iter index = registered_libs.begin(); index != registered_libs.end(); index++)
	{
		lua_pushcfunction(state, index->second);
		lua_setfield(state, -2, index->first.c_str());
	}

	lua_pop(state, 1);

	/* Add a fallback searcher for libs registered after state creation */
	lua_getglobal(state, "package");
	lua_getfield(state, -1, "searchers");
	lua_len(state, -1);
	int num_searchers = lua_tonumber(state, -1);
	lua_pop(state, 1);
	lua_pushcfunction(state, luaCheckRegistered);
	lua_seti(state, -2, num_searchers + 1);
	lua_pop(state, 2);

	for (reg_iter index = registered_funcs.begin(); index != registered_funcs.end(); index++)
	{
		lua_register(state, index->first.c_str(), index->second);
	}
}


/*
 * Serializes a range of Lua stack values into an iocsh command string
 * of the form function_name(arg0, arg1, ...). Arguments are read from
 * stack index first_arg through the top of the stack. Shared by the
 * direct-call and output-capture paths.
 */
static std::string buildIocshCommand(lua_State* state, const char* function_name, int first_arg)
{
	int top = lua_gettop(state);

	std::stringstream parameters;

	for (int index = first_arg; index <= top; index += 1)
	{
		if (index > first_arg)    { parameters << ", "; }

		switch (lua_type(state, index))
		{
			case LUA_TNIL:
				parameters << "0";
				break;

			case LUA_TNUMBER:
				parameters << lua_tostring(state, index);
				break;

			case LUA_TSTRING:
				parameters << '"';
				parameters << lua_tostring(state, index);
				parameters << '"';
				break;

			case LUA_TBOOLEAN:
				parameters << (lua_toboolean(state, index) ? "1" : "0");
				break;

			case LUA_TLIGHTUSERDATA:
			{
				void* userdata = lua_touserdata(state, index);

				lua_getglobal(state, "pdbbase");
				void* pdb = lua_touserdata(state, -1);
				lua_pop(state, 1);

				if (userdata == pdb)    { parameters << "pdbbase"; }
				else                    { parameters << "\"\""; }

				break;
			}

			default:
				parameters << "\"\"";
				break;
		}
	}

	std::stringstream cmd;
	cmd << function_name;
	cmd << "(";
	cmd << parameters.str();
	cmd << ")";

	return cmd.str();
}


/*
 * Function to be run when an ioc shell object is called.
 * Constructs a line of iocsh code and then uses iocshCmd
 * to run the line. Necessary due to epics base removal of
 * access to the ioc function registrar.
 */
static int l_call(lua_State* state)
{
	lua_getfield(state, 1, "function_name");
	const char* function_name = lua_tostring(state, lua_gettop(state));
	lua_pop(state, 1);

	std::string cmd = buildIocshCommand(state, function_name, 2);

	iocshCmd(cmd.c_str());

	return 0;
}


/*
 * Call handler for an iocsh function object's "capture" variant, e.g.
 * dbpr.capture("my:record", 2). Runs the function like a normal call
 * but redirects the calling thread's stdout for the duration of that
 * single command, returning what it would have printed as a string
 * rather than echoing it to the console.
 *
 * The redirect provided by epicsSetThreadStdout is per-thread, and
 * iocshCmd runs synchronously on the calling thread, so only the output
 * of this one command is captured. Only output routed through EPICS's
 * redirectable stdout (functions compiled against epicsStdio.h) is
 * captured; direct libc stdout/stderr writes are not.
 *
 * Returns the captured output (an empty string if the command printed
 * nothing), or nil if a capture buffer could not be created.
 */
static int l_capture(lua_State* state)
{
	lua_getfield(state, 1, "function_name");
	const char* function_name = lua_tostring(state, lua_gettop(state));
	lua_pop(state, 1);

	std::string cmd = buildIocshCommand(state, function_name, 2);

	/* A portable tmpfile() backs the capture: an in-memory FILE*
	 * (open_memstream, fmemopen) is not available on all supported
	 * targets (notably Windows, RTEMS, and vxWorks). */
	FILE* capture = tmpfile();

	if (capture == NULL)
	{
		/* No buffer available: run normally (output goes to console)
		 * and signal the failure to capture with a nil return. */
		iocshCmd(cmd.c_str());
		lua_pushnil(state);
		return 1;
	}

	FILE* prev = epicsGetThreadStdout();

	epicsSetThreadStdout(capture);
	iocshCmd(cmd.c_str());
	epicsSetThreadStdout(prev);

	long size = ftell(capture);

	if (size <= 0)
	{
		fclose(capture);
		lua_pushlstring(state, "", 0);
		return 1;
	}

	rewind(capture);

	char* buffer = (char*) malloc(sizeof(char) * size);

	if (buffer == NULL)
	{
		fclose(capture);
		return luaL_error(state, "Unable to allocate buffer for captured output.");
	}

	size_t read = fread(buffer, 1, size, capture);
	fclose(capture);

	lua_pushlstring(state, buffer, read);
	free(buffer);

	return 1;
}


/*
 * Parses the output of the iocsh help command to try
 * and find a given function name. Necessary due to the
 * removal of epics base access to the ioc function registrar.
 * Returns true/false if it finds a matching name.
 */
static bool parseHelp(const char* func_name)
{
	// If there was an issue with initial tmpfile, attempt retry
	if (temp_help == NULL)
	{
		temp_help = tmpfile();

		/*
		 * If things still don't work, then default to assuming
		 * everything is a potential iocsh function
		 */
		if (temp_help == NULL) { return true; }
	}

	FILE* prev = epicsGetThreadStdout();

	epicsSetThreadStdout(temp_help);
	iocshCmd("help()");
	epicsSetThreadStdout(prev);

	long size = ftell(temp_help);

	if (size <= 0)    { rewind(temp_help); return false; }

	rewind(temp_help);
	char* buffer = (char*) malloc(sizeof(char) * (size + 1));

	fread(buffer, 1, size, temp_help);
	buffer[size] = '\0';
	std::stringstream help_str;

	help_str.str(buffer);
	free(buffer);

	rewind(temp_help);

	std::string line;
	std::string element;

	int skipped_first_line = 0;

	while (std::getline(help_str, line, '\n'))
	{
		if (! skipped_first_line)
		{
			skipped_first_line = 1;
			continue;
		}

		std::stringstream check_line;
		check_line.str(line);

		while (std::getline(check_line, element, ' '))
		{
			if(! element.empty() && element == func_name)
			{
				return true;
			}
		}
	}

	return false;
}


/*
 * Replaces the basic index call function within lua in order
 * to recognize ioc shell functions. Any unknown variable
 * name is checked against the list of functions registered
 * in the ioc shell, if it exists, return a function object,
 * otherwise return Nil as normal.
 */
static int l_iocindex(lua_State* state)
{
	const char* symbol_name = lua_tostring(state, 2);

	if (std::string(symbol_name) == "exit")
	{
		lua_pushlightuserdata(state, NULL);
		return lua_error(state);
	}

	std::stringstream environ_check;

	environ_check << "return (os.getenv('";
	environ_check << symbol_name;
	environ_check << "'))";

	luaL_dostring(state, environ_check.str().c_str());

	if (! lua_isnil(state, -1)) { return 1; }

	lua_pop(state, 1);

	if (! parseHelp(symbol_name)) { return 0; }

	static const luaL_Reg func_meta[] = {
		{"__call", l_call},
		{NULL, NULL}
	};

	static const luaL_Reg capture_meta[] = {
		{"__call", l_capture},
		{NULL, NULL}
	};

	luaL_newmetatable(state, "func_meta");
	luaL_setfuncs(state, func_meta, 0);
	lua_pop(state, 1);

	luaL_newmetatable(state, "capture_meta");
	luaL_setfuncs(state, capture_meta, 0);
	lua_pop(state, 1);

	lua_newtable(state);
	luaL_setmetatable(state, "func_meta");

	lua_pushstring(state, symbol_name);
	lua_setfield(state, -2, "function_name");

	/* A sibling callable that runs the same function but captures its
	 * output, e.g. dbpr.capture("my:record", 2). It carries its own
	 * function_name so the capture __call handler can rebuild the
	 * command independently of the parent object. */
	lua_newtable(state);
	luaL_setmetatable(state, "capture_meta");

	lua_pushstring(state, symbol_name);
	lua_setfield(state, -2, "function_name");

	lua_setfield(state, -2, "capture");

	return 1;
}


/*
 * Put as a size-of function to trick lua into allowing
 * #ENABLE_HASH_COMMENTS, adds a global variable that
 * gets used by the lua shell to ignore lines that start
 * with '#' to enable some backwards compatibility.
 */
static int l_iochash_enable(lua_State* state)
{
	lua_pushstring(state, "YES");
	lua_setglobal(state, "LEPICS_HASH_COMMENTS");

	lua_pushstring(state, "Accepting iocsh-style comments");

	return 1;
}



/*
 * Replacement print function to be used instead
 * of the normal lua print. Used so that epics
 * stdout redirection will affect the lua print
 * statements.
 */
static int l_replaceprint(lua_State* state)
{
	int num_args = lua_gettop(state);  /* number of arguments */
	lua_getglobal(state, "tostring");

	for (int index = 1; index <= num_args; index += 1)
	{
		const char *s;
		size_t l;

		lua_pushvalue(state, -1);  /* function to be called */
		lua_pushvalue(state, index);   /* value to print */
		lua_call(state, 1, 1);

		s = lua_tolstring(state, -1, &l);  /* get result */

		if (s == NULL)
		{
			return luaL_error(state, "'tostring' must return a string to 'print'");
		}

		if (index > 1) { epicsStdoutPrintf("\t"); }

		epicsStdoutPrintf("%s", s);
		lua_pop(state, 1);  /* pop result */
	}

	epicsStdoutPrintf("\n");
	return 0;
}


int luaopen_iocsh (lua_State* state)
{
	static const luaL_Reg iocsh_meta[] = {
		{"__index", l_iocindex},
		{NULL, NULL}  /* sentinel */
	};

	static const luaL_Reg iocsh_funcs[] = {
		{NULL, NULL}
	};

	static const luaL_Reg hash_meta[] = {
		{"__len", l_iochash_enable},
		{NULL, NULL}
	};

	luaL_newmetatable(state, "iocsh_meta");
	luaL_setfuncs(state, iocsh_meta, 0);
	lua_pop(state, 1);

	luaL_newmetatable(state, "hash_enable_meta");
	luaL_setfuncs(state, hash_meta, 0);
	lua_pop(state, 1);

	luaL_newlib(state, iocsh_funcs);
	luaL_setmetatable(state, "iocsh_meta");

	lua_newtable(state);
	luaL_setmetatable(state, "hash_enable_meta");
	lua_setglobal(state, "ENABLE_HASH_COMMENTS");

	return 1;
}


static int l_nameState(lua_State* state);
static int l_registerState_deprecated(lua_State* state);

/*
 * info(library_or_object)
 *
 * Displays available functions/methods for a library table or
 * userdata object. Documentation is stored as a _doc field
 * (integer-indexed array of signature strings) on the table
 * itself or on the userdata's metatable.
 */
static int l_info(lua_State* L)
{
	if (lua_gettop(L) == 0)
	{
		printf("Usage:\n");
		printf("  info(library)  -- list functions in a library (e.g. info(epics))\n");
		printf("  info(object)   -- list methods/properties of an object\n");
		return 0;
	}

	if (lua_isnil(L, 1))
	{
		printf("Input is nil.\n");
		return 0;
	}

	/* Find the _doc table -- on the table itself or on its metatable */
	int found_doc = 0;

	if (lua_istable(L, 1))
	{
		lua_getfield(L, 1, "_doc");
		if (lua_istable(L, -1))    { found_doc = 1; }
		else                       { lua_pop(L, 1); }
	}

	if (!found_doc && lua_isuserdata(L, 1))
	{
		if (lua_getmetatable(L, 1))
		{
			lua_getfield(L, -1, "_doc");
			if (lua_istable(L, -1))    { found_doc = 1; }
			else                       { lua_pop(L, 1); }
			lua_remove(L, -2);
		}
	}

	if (found_doc)
	{
		int len = (int) luaL_len(L, -1);
		int i;
		for (i = 1; i <= len; i++)
		{
			lua_geti(L, -1, i);
			printf("  %s\n", lua_tostring(L, -1));
			lua_pop(L, 1);
		}
		lua_pop(L, 1);
		return 0;
	}

	/* Fallback for tables without _doc -- list keys */
	if (lua_istable(L, 1))
	{
		lua_pushnil(L);
		while (lua_next(L, 1))
		{
			if (lua_type(L, -2) == LUA_TSTRING)
			{
				const char* key = lua_tostring(L, -2);
				if (key[0] != '_')
					printf("  .%s\n", key);
			}
			lua_pop(L, 1);
		}
		return 0;
	}

	printf("No documentation available.\n");
	return 0;
}


/*
 * =========================================================================
 * Lua state reference counting
 *
 * States created by luaCreateState are tracked with a reference count.
 * The creator starts with refcount=1. Additional references (named
 * state registration, sequencer registration, etc.) increment the count.
 * luaStateUnref decrements the count and closes the state when it
 * reaches zero.
 * =========================================================================
 */

epicsShareFunc void luaStateRef(lua_State* state)
{
	if (! state)    { return; }

	epicsGuard<epicsMutex> guard(refcountMutex);

	std::map<lua_State*, int>::iterator it = state_refcounts.find(state);

	if (it != state_refcounts.end())
	{
		it->second++;
	}
	else
	{
		state_refcounts[state] = 1;
	}
}

epicsShareFunc void luaStateUnref(lua_State* state)
{
	if (! state)    { return; }

	bool should_close = false;
	epicsMutex* state_lock = NULL;

	{
		epicsGuard<epicsMutex> guard(refcountMutex);

		std::map<lua_State*, int>::iterator it = state_refcounts.find(state);

		if (it == state_refcounts.end())
		{
			/* State not managed by refcount -- close directly */
			should_close = true;
		}
		else
		{
			it->second--;

			if (it->second <= 0)
			{
				state_refcounts.erase(it);
				should_close = true;
			}
		}

		/* If the state is being closed, remove its per-state lock from
		 * the registry (still under refcountMutex, so removal is atomic
		 * with the refcount reaching zero). The mutex object itself is
		 * deleted below, after the guard is released. Any legitimate
		 * lock holder also holds a state reference, so the refcount
		 * cannot reach zero while the lock is held. */
		if (should_close)
		{
			std::map<lua_State*, epicsMutex*>::iterator mit = state_mutexes.find(state);

			if (mit != state_mutexes.end())
			{
				state_lock = mit->second;
				state_mutexes.erase(mit);
			}
		}
	}

	if (state_lock)    { delete state_lock; }

	if (should_close)
	{
		lua_close(state);
	}
}

/*
 * Return the current reference count of a managed state, or 0 if the
 * state is not tracked (NULL, or a raw luaL_newstate not created via
 * luaCreateState). Intended for introspection and tests that need to
 * assert ownership invariants (e.g. that a lock holder also holds a
 * reference).
 */
epicsShareFunc int luaStateRefCount(lua_State* state)
{
	if (! state)    { return 0; }

	epicsGuard<epicsMutex> guard(refcountMutex);

	std::map<lua_State*, int>::iterator it = state_refcounts.find(state);

	return (it != state_refcounts.end()) ? it->second : 0;
}


/*
 * Acquire the per-state lock for a lua_State. Serializes access to
 * the state's Lua stack across records/subsystems that may share it
 * (e.g. named states used by DTYP device support, luascript records,
 * and the shell). The lock is recursive (epicsMutex), so a thread may
 * take it multiple times.
 *
 * States not created via luaCreateState (e.g. raw luaL_newstate) are
 * not tracked and locking is a safe no-op.
 */
epicsShareFunc void luaLockState(lua_State* state)
{
	if (! state)    { return; }

	epicsMutex* state_lock = NULL;

	{
		epicsGuard<epicsMutex> guard(refcountMutex);

		std::map<lua_State*, epicsMutex*>::iterator it = state_mutexes.find(state);

		if (it != state_mutexes.end())    { state_lock = it->second; }
	}

	/* Lock outside the registry guard: a blocking wait on the state
	 * lock must not serialize through refcountMutex. The pointer stays
	 * valid because the caller holds a reference to the state. */
	if (state_lock)    { state_lock->lock(); }
}

epicsShareFunc void luaUnlockState(lua_State* state)
{
	if (! state)    { return; }

	epicsMutex* state_lock = NULL;

	{
		epicsGuard<epicsMutex> guard(refcountMutex);

		std::map<lua_State*, epicsMutex*>::iterator it = state_mutexes.find(state);

		if (it != state_mutexes.end())    { state_lock = it->second; }
	}

	if (state_lock)    { state_lock->unlock(); }
}


/*
 * Built-in Lua globals provided by every state created via
 * luaCreateState. This is the single, authoritative listing of the
 * module's canonical globals (replacing the previously scattered
 * lua_register calls). "print" overrides the stdlib global, so this
 * table is applied after luaL_openlibs. "iocsh" is not here because it
 * is a module (luaL_requiref), not a plain global.
 */
static const luaL_Reg lua_builtins[] = {
	{"print",        l_replaceprint},
	{"info",         l_info},
	{"luaNameState", l_nameState},
	{"luaRunString", l_luaRunString},
	{"luaRunFile",   l_luaRunFile},
	{"luaShell",     l_luaShell},
	{"luaAddPath",   l_luaAddPath},
	{"luaAddModule", l_luaAddModule},
	{NULL, NULL}
};

/*
 * Deprecated aliases retained for backward compatibility, each
 * forwarding to a canonical function. Stage 7 wraps these with
 * one-time deprecation warnings; keeping them in their own table makes
 * that a single localized change.
 *
 *   luaRegisterState -> luaNameState
 *   luaSpawn         -> luaRunFile(async=true)
 *   luash            -> luaShell
 *   luaCmd           -> luaRunString
 *   luaLoadFile      -> luaRunFile
 */
static const luaL_Reg lua_deprecated[] = {
	{"luaRegisterState", l_registerState_deprecated},
	{"luaSpawn",         l_luaSpawn},
	{"luash",            l_luash},
	{"luaCmd",           l_luaCmd},
	{"luaLoadFile",      l_luaLoadFile},
	{NULL, NULL}
};

/*
 * Generates a new lua state for the caller,
 * binds in the defined epics libraries and
 * functions. The state starts with a reference count of 1.
 */
epicsShareFunc lua_State* luaCreateState()
{
	lua_State* output = luaL_newstate();
	luaL_openlibs(output);
	luaLoadRegistered(output);

	/* Apply registered paths to package.path and package.cpath */
	{
		epicsGuard<epicsMutex> guard(registryMutex);
		rebuildPaths(output);
	}

	/* Register the module's built-in globals. These tables are the
	 * single listing of every Lua global provided by luaCreateState.
	 * Applied after luaL_openlibs so that "print" overrides the stdlib
	 * global. "iocsh" is handled separately below because it is a
	 * module (luaL_requiref), not a plain global. */
	for (const luaL_Reg* b = lua_builtins; b->name != NULL; b++)
	{
		lua_register(output, b->name, b->func);
	}

	/* Deprecated aliases -> canonical functions. Kept working for
	 * backward compatibility; Stage 7 wraps these with one-time
	 * deprecation warnings. Grouped here so that wrapping is a single,
	 * localized change. */
	for (const luaL_Reg* d = lua_deprecated; d->name != NULL; d++)
	{
		lua_register(output, d->name, d->func);
	}

	/* iocsh is a module table, not a global function, so it uses
	 * luaL_requiref rather than the built-ins table above. */
	luaL_requiref(output, "iocsh", luaopen_iocsh, 1);
	lua_pop(output, 1);

	/* Initial reference count of 1 (owned by the caller) */
	luaStateRef(output);

	/* Create the per-state lock. Lifetime matches the reference count:
	 * destroyed in luaStateUnref when the state is closed. */
	{
		epicsGuard<epicsMutex> guard(refcountMutex);
		if (state_mutexes.find(output) == state_mutexes.end())
		{
			state_mutexes[output] = new epicsMutex;
		}
	}

	return output;
}


/*
 * =========================================================================
 * State naming family (Stage 3)
 * =========================================================================
 *
 * Canonical verbs (all C-only except the Lua self-naming binding):
 *   luaFindState(name)         - lookup only; NULL if not bound
 *   luaGetState(name)          - get-or-create-and-bind
 *   luaNameState(state, name)  - bind an existing state to a name
 *   luaStateIsNamed(state)     - predicate: is this state bound to any name?
 *
 * "Register" is reserved for extension registration
 * (luaRegisterFunction / luaRegisterLibrary). The old names
 * (luaNamedState / luaFindNamedState / luaRegisterState /
 * luaStateIsRegistered) are retained as deprecated aliases below.
 */

/*
 * Looks up a named lua_State without creating one.
 * Returns NULL if no state is bound under the given name.
 */
epicsShareFunc lua_State* luaFindState(const char* name)
{
	if (! name) { return NULL; }

	epicsGuard<epicsMutex> guard(namedStatesMutex);

	std::string state_name(name);

	std::map<std::string, lua_State*>::iterator it = named_states.find(state_name);

	if (it != named_states.end()) { return it->second; }

	return NULL;
}


/*
 * Binds an existing lua_State to a name so that it can be retrieved
 * later with luaGetState/luaFindState. This allows luascript records
 * and DTYP device support to reference a state via "@statename".
 *
 * Rebinding a name to a *different* state is rejected (logged and
 * ignored) to avoid leaking the previously-bound state's registration
 * reference and silently redirecting existing users.
 */
epicsShareFunc void luaNameState(lua_State* state, const char* name)
{
	if (! state || ! name) { return; }

	epicsGuard<epicsMutex> guard(namedStatesMutex);

	std::map<std::string, lua_State*>::iterator it = named_states.find(std::string(name));

	if (it != named_states.end())
	{
		/* Same name already bound to the same state: no-op. */
		if (it->second == state)    { return; }

		errlogPrintf("luaNameState: name '%s' is already bound to a different Lua state; ignoring\n", name);
		return;
	}

	named_states[std::string(name)] = state;
	luaStateRef(state);  /* named binding holds a reference */
}


/*
 * Get-or-create a named lua_State. Returns the state bound to 'name'
 * if one exists, otherwise creates a fresh state, binds it to the
 * name, and returns it. Composed from luaFindState + luaCreateState +
 * luaNameState.
 */
epicsShareFunc lua_State* luaGetState(const char* name)
{
	if (! name) { return NULL; }

	lua_State* existing = luaFindState(name);

	if (existing != NULL)    { return existing; }

	lua_State* output = luaCreateState();

	luaNameState(output, name);

	return output;
}


/*
 * Returns non-zero if the given lua_State is bound to any name (i.e.,
 * it should not be closed by the caller).
 */
epicsShareFunc int luaStateIsNamed(lua_State* state)
{
	if (! state) { return 0; }

	epicsGuard<epicsMutex> guard(namedStatesMutex);

	for (std::map<std::string, lua_State*>::iterator it = named_states.begin(); it != named_states.end(); it++)
	{
		if (it->second == state) { return 1; }
	}

	return 0;
}


/*
 * Deprecated aliases. These forward to the canonical verbs above and
 * emit a one-time deprecation warning naming the replacement.
 */
epicsShareFunc lua_State* luaNamedState(const char* name)
{
	luaDeprecated("luaNamedState", "luaGetState");
	return luaGetState(name);
}

epicsShareFunc lua_State* luaFindNamedState(const char* name)
{
	luaDeprecated("luaFindNamedState", "luaFindState");
	return luaFindState(name);
}

epicsShareFunc void luaRegisterState(lua_State* state, const char* name)
{
	luaDeprecated("luaRegisterState", "luaNameState");
	luaNameState(state, name);
}

epicsShareFunc int luaStateIsRegistered(lua_State* state)
{
	luaDeprecated("luaStateIsRegistered", "luaStateIsNamed");
	return luaStateIsNamed(state);
}


/*
 * Lua-callable wrapper: bind the calling Lua state to a name.
 *
 *   luaNameState("mydriver")
 */
static int l_nameState(lua_State* state)
{
	const char* name = luaL_checkstring(state, 1);

	/* If the name is already bound to a *different* state, this is a
	 * naming collision -- abort the script rather than silently
	 * corrupting the shared-state mapping. */
	lua_State* existing = luaFindState(name);

	if (existing != NULL && existing != state)
	{
		return luaL_error(state, "luaNameState: name '%s' is already bound to a different Lua state", name);
	}

	luaNameState(state, name);

	return 0;
}

/*
 * Deprecated Lua-callable wrapper for the "luaRegisterState" global.
 * Distinct from l_nameState so that only the deprecated alias warns;
 * the canonical luaNameState global does not.
 */
static int l_registerState_deprecated(lua_State* state)
{
	luaDeprecated("luaRegisterState", "luaNameState");
	return l_nameState(state);
}


/*
 * =========================================================================
 * Path management: luaAddPath / luaAddModule
 * =========================================================================
 *
 * luaAddPath registers a directory so that:
 *   - require() finds .lua files via package.path
 *   - require() finds .so/.dll files via package.cpath
 *   - luaLocateFile finds scripts (luaLoadFile, @file, luaSpawn, etc.)
 *
 * luaAddModule is a convenience wrapper that constructs lib/<arch>/
 * and bin/<arch>/ paths from a module's top directory.
 *
 * Paths registered via luaAddPath are applied to:
 *   - The calling Lua state (when called from Lua)
 *   - All future states created via luaCreateState
 *
 * Duplicate paths are silently ignored.
 */

/*
 * Save the pristine package.path and package.cpath values into
 * the Lua registry. Called once per state, before any paths are
 * modified. Subsequent calls are no-ops.
 */
static void ensureDefaultPaths(lua_State* state)
{
	lua_getfield(state, LUA_REGISTRYINDEX, "_lua_default_path");

	if (lua_isnil(state, -1))
	{
		lua_pop(state, 1);

		lua_getglobal(state, "package");

		lua_getfield(state, -1, "path");
		lua_setfield(state, LUA_REGISTRYINDEX, "_lua_default_path");

		lua_getfield(state, -1, "cpath");
		lua_setfield(state, LUA_REGISTRYINDEX, "_lua_default_cpath");

		lua_pop(state, 1);  /* pop package */
	}
	else
	{
		lua_pop(state, 1);
	}
}

/*
 * Rebuild package.path and package.cpath on a state from the path
 * registry so that require() sees the same directories as
 * luaLocateFile. Directories are applied env_paths first, then
 * registered_paths (matching luaLocateFile's search order). Caller
 * must hold registryMutex.
 */
static void rebuildPaths(lua_State* state)
{
	/* Pick up any current/appended LUA_SCRIPT_PATH directories so
	 * require() sees them too. Caller holds registryMutex, so use the
	 * lock-free core. */
	ingestScriptPathLocked();

	ensureDefaultPaths(state);

	/* Build prefix strings: env_paths first, then registered_paths. */
	std::string path_prefix;
	std::string cpath_prefix;

	std::vector<std::string> ordered;
	ordered.reserve(env_paths.size() + registered_paths.size());
	ordered.insert(ordered.end(), env_paths.begin(), env_paths.end());
	ordered.insert(ordered.end(), registered_paths.begin(), registered_paths.end());

	for (size_t i = 0; i < ordered.size(); i++)
	{
		const std::string& dir = ordered[i];

		path_prefix += dir + "/?.lua;";
		path_prefix += dir + "/?/init.lua;";

		#ifdef _WIN32
		cpath_prefix += dir + "/?.dll;";
		#else
		cpath_prefix += dir + "/?.so;";
		#endif
	}

	/* Retrieve saved defaults */
	lua_getfield(state, LUA_REGISTRYINDEX, "_lua_default_path");
	const char* def_path = lua_tostring(state, -1);

	lua_getfield(state, LUA_REGISTRYINDEX, "_lua_default_cpath");
	const char* def_cpath = lua_tostring(state, -1);

	std::string new_path  = path_prefix  + (def_path  ? def_path  : "");
	std::string new_cpath = cpath_prefix + (def_cpath ? def_cpath : "");

	lua_pop(state, 2);

	/* Set the rebuilt paths */
	lua_getglobal(state, "package");

	lua_pushstring(state, new_path.c_str());
	lua_setfield(state, -2, "path");

	lua_pushstring(state, new_cpath.c_str());
	lua_setfield(state, -2, "cpath");

	lua_pop(state, 1);  /* pop package */
}


/*
 * Add a directory to the global path registry. The directory is
 * searched by require() (via package.path/cpath) and by luaLocateFile
 * (for luaLoadFile, @file, luaSpawn, etc.) on all states created
 * after this call.
 *
 * Duplicate directories are silently ignored.
 */
epicsShareFunc void luaAddPath(const char* directory)
{
	if (! directory || ! directory[0])    { return; }

	epicsGuard<epicsMutex> guard(registryMutex);

	/* Duplicate check */
	std::string dir(directory);

	for (size_t i = 0; i < registered_paths.size(); i++)
	{
		if (registered_paths[i] == dir)    { return; }
	}

	registered_paths.push_back(dir);
}


/*
 * Add an EPICS module's lib/<arch>/ and bin/<arch>/ directories
 * to the path registry. Reads ARCH from the environment
 * to determine the architecture subdirectory.
 */
epicsShareFunc void luaAddModule(const char* module_top)
{
	if (! module_top || ! module_top[0])    { return; }

	const char* arch = std::getenv("ARCH");

	if (! arch || ! arch[0])
	{
		errlogPrintf("luaAddModule: ARCH not set\n");
		return;
	}

	std::string top(module_top);
	std::string archstr(arch);

	luaAddPath((top + "/lib/" + archstr).c_str());
	luaAddPath((top + "/bin/" + archstr).c_str());
}


/*
 * Lua-callable wrapper for luaAddPath.
 * Registers the path globally and applies it to the calling state.
 *
 *   luaAddPath("/path/to/libs")
 */
int l_luaAddPath(lua_State* state)
{
	const char* dir = luaL_checkstring(state, 1);

	{
		/* Global registration (also used by luaLocateFile) */
		luaAddPath(dir);

		/* Rebuild package.path/cpath on calling state */
		epicsGuard<epicsMutex> guard(registryMutex);
		rebuildPaths(state);
	}

	return 0;
}


/*
 * Lua-callable wrapper for luaAddModule.
 * Adds lib/<arch>/ and bin/<arch>/ for the given module top directory.
 *
 *   luaAddModule("/path/to/module")
 *   luaAddModule("../..")
 */
int l_luaAddModule(lua_State* state)
{
	const char* top = luaL_checkstring(state, 1);

	{
		/* Global registration */
		luaAddModule(top);

		/* Rebuild package.path/cpath on calling state */
		epicsGuard<epicsMutex> guard(registryMutex);
		rebuildPaths(state);
	}

	return 0;
}
