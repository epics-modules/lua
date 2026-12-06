#include "devUtil.h"

#include <string>
#include <cstdlib>
#include <cstring>
#include <cctype>

#include "link.h"

#include <errlog.h>
#include <epicsExport.h>
#include <epicsTypes.h>
#include <epicsVersion.h>
#include <dbFldTypes.h>
#include <dbCommon.h>
#include <recGbl.h>
#include <alarm.h>

#include "luaEpics.h"

/*
 * Quote/paren-aware scanning helpers for INP/OUT parsing.
 *
 * The INP/OUT string has the form:
 *   "filename function(param1, param2, ...) [portname]"
 * where a param may itself contain spaces, commas, or parentheses if
 * quoted ("..."/'...') or nested. The old parser split on the first
 * and last space and the first/last parenthesis, which mis-parsed any
 * quoted space (read as the portname delimiter) or quoted/nested
 * parenthesis. These helpers scan while tracking quote state and
 * paren/bracket/brace depth so structure inside quotes/parens is
 * preserved.
 */
namespace {

/* Advance past one character, updating quote state. Returns the index
 * just after the (possibly escaped) character. */
static size_t scanChar(const std::string& s, size_t i, char& quote)
{
	char c = s[i];

	if (quote)
	{
		if (c == '\\' && i + 1 < s.size())    { return i + 2; }  /* escaped */
		if (c == quote)                       { quote = '\0'; }
		return i + 1;
	}

	if (c == '"' || c == '\'')    { quote = c; }

	return i + 1;
}

/* Find the first top-level (not quoted, depth 0) whitespace character,
 * or npos. */
static size_t findTopLevelSpace(const std::string& s, size_t start)
{
	char quote = '\0';
	int depth = 0;

	for (size_t i = start; i < s.size(); )
	{
		char c = s[i];

		if (!quote)
		{
			if (c == '(' || c == '[' || c == '{')    { depth += 1; }
			else if (c == ')' || c == ']' || c == '}') { if (depth > 0) depth -= 1; }
			else if (depth == 0 && isspace((unsigned char) c)) { return i; }
		}

		i = scanChar(s, i, quote);
	}

	return std::string::npos;
}

/* Find the matching top-level '(' and its matching ')', quote/nesting
 * aware. Sets open/close to their indices; returns true if a balanced
 * top-level (...) was found. */
static bool findParens(const std::string& s, size_t start, size_t& open, size_t& close)
{
	char quote = '\0';
	int depth = 0;
	open = std::string::npos;
	close = std::string::npos;

	for (size_t i = start; i < s.size(); )
	{
		char c = s[i];

		if (!quote)
		{
			if (c == '(')
			{
				if (depth == 0 && open == std::string::npos)    { open = i; }
				depth += 1;
			}
			else if (c == ')')
			{
				depth -= 1;
				if (depth == 0 && open != std::string::npos)    { close = i; return true; }
			}
		}

		i = scanChar(s, i, quote);
	}

	return false;
}

/* Trim leading/trailing ASCII whitespace. */
static std::string trim(const std::string& s)
{
	size_t a = s.find_first_not_of(" \t\r\n");
	if (a == std::string::npos)    { return std::string(); }
	size_t b = s.find_last_not_of(" \t\r\n");
	return s.substr(a, b - a + 1);
}

}  /* anonymous namespace */

extern "C"
{
	Protocol* parseINPOUT(const struct link* inpout)
	{
		Protocol* output = new Protocol();
		
		std::string code(inpout->value.instio.string);
		
		if (code.empty())
		{
			errlogPrintf("Error parsing INP string, format is '@filename function [portname]'\n");
			delete output;
			return NULL;
		}
		
		/* filename: up to the first top-level whitespace. */
		size_t fn_end = findTopLevelSpace(code, 0);
		std::string filename = (fn_end == std::string::npos) ? code : code.substr(0, fn_end);
		
		strncpy(output->filename, filename.c_str(), sizeof(output->filename) - 1);
		output->filename[sizeof(output->filename) - 1] = '\0';
		
		/* The remainder is "function(params) [portname]". */
		std::string rest = (fn_end == std::string::npos) ? std::string() : trim(code.substr(fn_end + 1));
		
		std::string function;   /* "name(params)" portion */
		
		/* Locate the top-level (...) that delimits the parameter list. */
		size_t open = std::string::npos, close = std::string::npos;
		bool has_parens = findParens(rest, 0, open, close);
		
		/* Detect an unbalanced single paren (has one but not a matched
		 * pair) to preserve the previous error behavior. */
		bool any_open  = rest.find('(') != std::string::npos;
		bool any_close = rest.find(')') != std::string::npos;
		
		if ((any_open || any_close) && !has_parens)
		{
			errlogPrintf("Error parsing function parameters, format is 'function_name(param1,param2,...)'\n");
			delete output;
			return NULL;
		}
		
		if (has_parens)
		{
			/* function name is everything up to the '('; params are
			 * inside; portname is the top-level token after ')'. */
			strncpy(output->function_name, trim(rest.substr(0, open)).c_str(), sizeof(output->function_name) - 1);
			output->function_name[sizeof(output->function_name) - 1] = '\0';
			
			std::string params = rest.substr(open + 1, close - open - 1);
			strncpy(output->param_list, params.c_str(), sizeof(output->param_list) - 1);
			output->param_list[sizeof(output->param_list) - 1] = '\0';
			
			std::string after = trim(rest.substr(close + 1));
			if (!after.empty())
			{
				/* portname is the first top-level token after ')'. */
				size_t sp = findTopLevelSpace(after, 0);
				std::string port = (sp == std::string::npos) ? after : after.substr(0, sp);
				strncpy(output->portname, port.c_str(), sizeof(output->portname) - 1);
				output->portname[sizeof(output->portname) - 1] = '\0';
			}
		}
		else
		{
			/* No parameter list. "function [portname]". */
			size_t sp = findTopLevelSpace(rest, 0);
			std::string fname = (sp == std::string::npos) ? rest : rest.substr(0, sp);
			strncpy(output->function_name, fname.c_str(), sizeof(output->function_name) - 1);
			output->function_name[sizeof(output->function_name) - 1] = '\0';
			
			if (sp != std::string::npos)
			{
				std::string port = trim(rest.substr(sp + 1));
				strncpy(output->portname, port.c_str(), sizeof(output->portname) - 1);
				output->portname[sizeof(output->portname) - 1] = '\0';
			}
		}
		
		/*
		 * If the filename doesn't resolve to a file on disk, treat it
		 * as a named state (same convention as luascriptRecord's CODE
		 * field). This allows DTYP "lua" records to share a Lua state
		 * bound with luaNameState().
		 *
		 * INP/OUT format:
		 *   "@script.lua function(params) [portname]"  -- file-based
		 *   "@statename function(params)"              -- named state
		 *
		 * Ownership: a Protocol always owns exactly one reference on its
		 * state, held for the Protocol's lifetime (which, in practice,
		 * is the IOC lifetime -- records are not destroyed at runtime).
		 * The file-based branch gets that reference from luaCreateState;
		 * the named branch must take one explicitly with luaStateRef so
		 * the shared state cannot be closed out from under the record
		 * when the creator or the named binding releases its own
		 * reference.
		 */
		std::string located = luaLocateFile(std::string(output->filename));
		
		if (located.empty())
		{
			/* Not a file -- try as a named state */
			lua_State* named = luaFindState(output->filename);
			
			if (named)
			{
				luaStateRef(named);
				output->state = named;
				return output;
			}
			
			/*
			 * Neither a loadable script file nor a registered state.
			 * This is almost always a typo in the script path or in the
			 * state name (luaNameState). Report both things that were
			 * tried rather than the misleading "Error loading file",
			 * then fail so the record goes to LINK_ALARM.
			 */
			errlogPrintf("Error in INP/OUT (\"%s\"): '%s' is neither a loadable script file "
			             "(check LUA_SCRIPT_PATH) nor a registered Lua state (luaNameState). "
			             "Check the script path or the state name.\n",
			             inpout->value.instio.string, output->filename);
			delete output;
			return NULL;
		}
		
		/* File found -- create a new state and load */
		output->state = luaCreateState();
		
		if (luaLoadScript(output->state, output->filename))
		{
			errlogPrintf("Error loading file: %s\n", output->filename);
			luaStateUnref(output->state);
			delete output;
			return NULL;
		}
		
		lua_pushstring(output->state, output->portname);
		lua_setglobal(output->state, "PORT");
		
		return output;
	}
	
	int runFunction(Protocol* proto, dbCommon* record, epicsEnum16 alarm_condition)
	{
		int params = luaLoadParams(proto->state, proto->param_list);
		
		int status = lua_pcall(proto->state, params + 1, 1, 0);
		
		if (status)
		{
			/* The Lua error object is usually a string, but guard the
			 * NULL case (non-string error) so std::string isn't
			 * constructed from NULL (undefined behavior). */
			const char* msg = lua_tostring(proto->state, -1);
			std::string err(msg ? msg : "(non-string Lua error)");
			lua_pop(proto->state, 1);
			
			errlogPrintf("%s: calling %s in %s resulted in error: %s\n",
			             record->name, proto->function_name, proto->filename, err.c_str());
			
			/* Attach the reason to the record. On base 7.0.6+ the alarm
			 * message (amsg) is visible over Channel Access, matching the
			 * luascript record's ERR field behavior. */
#if EPICS_VERSION_INT >= VERSION_INT(7, 0, 6, 0)
			recGblSetSevrMsg(record, alarm_condition, INVALID_ALARM, "lua: %s", err.c_str());
#else
			recGblSetSevr(record, alarm_condition, INVALID_ALARM);
#endif
		}
		
		return status;
	}

	/*
	 * Fill a typed C array `bptr` of element type `ftvl` from a Lua table
	 * at stack index `idx`. Writes up to `nelm` elements, stopping at the
	 * first nil. Returns the number of elements written, or -1 if the
	 * value is not a table.
	 *
	 * DBF_* macros are used (rather than raw enum values) because the
	 * dbFldTypes.h numbering shifted between base 3.15 and 7.0 when
	 * INT64/UINT64 were inserted.
	 */
	long luaTableToBuffer(lua_State* state, int idx, short ftvl, void* bptr, long nelm)
	{
		if (lua_type(state, idx) != LUA_TTABLE)    { return -1; }

		/* Count the contiguous (non-nil) elements, capped at nelm. */
		long count = 0;
		while (count < nelm)
		{
			lua_geti(state, idx, count + 1);
			int t = lua_type(state, -1);
			lua_pop(state, 1);
			if (t == LUA_TNIL)    { break; }
			count += 1;
		}

		for (long i = 0; i < count; i += 1)
		{
			lua_geti(state, idx, i + 1);

			switch (ftvl)
			{
				case DBF_CHAR:
					((epicsInt8*)   bptr)[i] = (epicsInt8)   lua_tointeger(state, -1);
					break;
				case DBF_UCHAR:
					((epicsUInt8*)  bptr)[i] = (epicsUInt8)  lua_tointeger(state, -1);
					break;
				case DBF_SHORT:
					((epicsInt16*)  bptr)[i] = (epicsInt16)  lua_tointeger(state, -1);
					break;
				case DBF_USHORT:
					((epicsUInt16*) bptr)[i] = (epicsUInt16) lua_tointeger(state, -1);
					break;
				case DBF_LONG:
					((epicsInt32*)  bptr)[i] = (epicsInt32)  lua_tointeger(state, -1);
					break;
				case DBF_ULONG:
					((epicsUInt32*) bptr)[i] = (epicsUInt32) lua_tointeger(state, -1);
					break;
#ifdef DBF_INT64
				case DBF_INT64:
					((epicsInt64*)  bptr)[i] = (epicsInt64)  lua_tointeger(state, -1);
					break;
				case DBF_UINT64:
					((epicsUInt64*) bptr)[i] = (epicsUInt64) lua_tointeger(state, -1);
					break;
#endif
				case DBF_FLOAT:
					((epicsFloat32*) bptr)[i] = (epicsFloat32) lua_tonumber(state, -1);
					break;
				case DBF_DOUBLE:
					((epicsFloat64*) bptr)[i] = (epicsFloat64) lua_tonumber(state, -1);
					break;
				case DBF_STRING:
				{
					char* slot = ((char*) bptr) + (i * MAX_STRING_SIZE);
					const char* s = lua_tostring(state, -1);
					memset(slot, 0, MAX_STRING_SIZE);
					if (s != NULL)
					{
						strncpy(slot, s, MAX_STRING_SIZE - 1);
						slot[MAX_STRING_SIZE - 1] = '\0';
					}
					break;
				}
				default:
					/* Unsupported element type: leave as-is. */
					break;
			}

			lua_pop(state, 1);
		}

		return count;
	}

	/*
	 * Push a Lua table built from `count` elements of a typed C array
	 * `bptr` of element type `ftvl`. The table is left at the top of the
	 * stack.
	 */
	void luaBufferToTable(lua_State* state, short ftvl, const void* bptr, long count)
	{
		lua_createtable(state, (int) count, 0);

		for (long i = 0; i < count; i += 1)
		{
			switch (ftvl)
			{
				case DBF_CHAR:
					lua_pushinteger(state, ((const epicsInt8*)   bptr)[i]);
					break;
				case DBF_UCHAR:
					lua_pushinteger(state, ((const epicsUInt8*)  bptr)[i]);
					break;
				case DBF_SHORT:
					lua_pushinteger(state, ((const epicsInt16*)  bptr)[i]);
					break;
				case DBF_USHORT:
					lua_pushinteger(state, ((const epicsUInt16*) bptr)[i]);
					break;
				case DBF_LONG:
					lua_pushinteger(state, ((const epicsInt32*)  bptr)[i]);
					break;
				case DBF_ULONG:
					lua_pushinteger(state, ((const epicsUInt32*) bptr)[i]);
					break;
#ifdef DBF_INT64
				case DBF_INT64:
					lua_pushinteger(state, ((const epicsInt64*)  bptr)[i]);
					break;
				case DBF_UINT64:
					lua_pushinteger(state, (lua_Integer) ((const epicsUInt64*) bptr)[i]);
					break;
#endif
				case DBF_FLOAT:
					lua_pushnumber(state, ((const epicsFloat32*) bptr)[i]);
					break;
				case DBF_DOUBLE:
					lua_pushnumber(state, ((const epicsFloat64*) bptr)[i]);
					break;
				case DBF_STRING:
					lua_pushstring(state, ((const char*) bptr) + (i * MAX_STRING_SIZE));
					break;
				default:
					lua_pushnil(state);
					break;
			}

			lua_rawseti(state, -2, i + 1);
		}
	}
}
