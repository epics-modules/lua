#include <math.h>
#include <alarm.h>
#include <dbEvent.h>
#include <dbAccess.h>
#include <devSup.h>
#include <recSup.h>
#include <recGbl.h>
#include <errlog.h>
#include <callback.h>
#include <dbLock.h>
#include <menuIvoa.h>
#include <epicsMutex.h>
#include <epicsGuard.h>

#include <epicsExport.h>

#define GEN_SIZE_OFFSET
#include "luascriptRecord.h"
#undef  GEN_SIZE_OFFSET

#include "luaEpics.h"

#include <sstream>

#include <cstring>
#include <cctype>
#include <cmath>
#include <epicsMath.h>
#include <vector>
#include <stdlib.h>
#include <stdio.h>

#define NUM_ARGS 10
#define STR_ARGS 10
#define NUM_OUT  10

#define STRING_SIZE 256

/* Buffer size for CODE/PCODE/CALL. Must match size(121) for CODE (and
 * PCAL) in luascriptRecord.dbd: holds up to CODE_SIZE-1 chars + NUL. */
#define CODE_SIZE 121

#define VAL_CHANGE  1
#define SVAL_CHANGE 2

#define NO_CA_LINKS     0
#define CA_LINKS_ALL_OK 1
#define CA_LINKS_NOT_OK 2

#include "epicsVersion.h"
#ifdef VERSION_INT

# if EPICS_VERSION_INT < VERSION_INT(3,16,0,2)
#  define RECSUPFUN_CAST (RECSUPFUN)
# else
#  define RECSUPFUN_CAST
# endif

# if EPICS_VERSION_INT < VERSION_INT(3,16,0,1)
#   define dbLinkIsConstant(lnk) ((lnk)->type == CONSTANT)
#   define dbLinkIsVolatile(lnk) ((lnk)->type == CA_LINK)
# endif

#else
# define RECSUPFUN_CAST (RECSUPFUN)
# define dbLinkIsConstant(lnk) ((lnk)->type == CONSTANT)
# define dbLinkIsVolatile(lnk) ((lnk)->type == CA_LINK)
#endif

enum TableOutput
{
	Integers,
	Characters,
	Numbers
};

/* Lua variable names for numeric and string fields */
static const char NUM_NAMES[NUM_ARGS][2] = {"A","B","C","D","E","F","G","H","I","J"};
static const char STR_NAMES[STR_ARGS][3] = {"AA","BB","CC","DD","EE","FF","GG","HH","II","JJ"};

static const char CHANGED_NUM_NAMES[NUM_ARGS][3] = {"_A","_B","_C","_D","_E","_F","_G","_H","_I","_J"};
static const char CHANGED_STR_NAMES[STR_ARGS][4] = {"_AA","_BB","_CC","_DD","_EE","_FF","_GG","_HH","_II","_JJ"};

/* Size of each input-description field (ADSC..JDSC, AADN..JJDN). Must
 * match size(20) in luascriptRecord.dbd: up to 19 chars + NUL. */
#define DESC_SIZE 20

/* Lua reserved words -- rejected as alias names so an alias cannot name a
 * global that script code is unable to reference as a bare identifier. */
static const char* const LUA_KEYWORDS[] = {
	"and", "break", "do", "else", "elseif", "end", "false", "for",
	"function", "goto", "if", "in", "local", "nil", "not", "or",
	"repeat", "return", "then", "true", "until", "while"
};

/*
 * Tracks alias names already claimed within a single process cycle so
 * duplicates (across both the numeric and string loops) can be rejected,
 * first-claim-wins. Fixed capacity (every input can claim at most one
 * alias), so no allocation.
 */
typedef struct AliasClaims {
	char   names[NUM_ARGS + STR_ARGS][DESC_SIZE];
	int    count;
} AliasClaims;


static long init_record(dbCommon* common, int pass);
static long process(dbCommon* common);
static long special(dbAddr *paddr, int after);
static void luaExecCallback(CALLBACK* cb);
static void compilePcal(luascriptRecord* record);
static long get_precision(const dbAddr* paddr, long* precision);
static long get_units(dbAddr* paddr, char* units);
static long get_graphic_double(dbAddr* paddr, struct dbr_grDouble* pgd);
static long get_control_double(dbAddr* paddr, struct dbr_ctrlDouble* pcd);
static long get_alarm_double(dbAddr* paddr, struct dbr_alDouble* pad);
static void checkAlarms(luascriptRecord* record);
static void monitor(luascriptRecord* record);

typedef struct ScriptDSET
{
	long       number;
	DEVSUPFUN  dev_report;
	DEVSUPFUN  init;
	DEVSUPFUN  init_record;
	DEVSUPFUN  get_ioint_info;
	DEVSUPFUN  write;
} ScriptDSET;

typedef struct rpvtStruct {
	CALLBACK	luaExecCb;
	CALLBACK	doOutCb;
	CALLBACK	checkLinkCb;
	short		wd_id_1_LOCK;
	short		caLinkStat; /* NO_CA_LINKS,CA_LINKS_ALL_OK,CA_LINKS_NOT_OK */
	short		outlink_field_type;
	short		luaError;
	short		luaReturnType; /* LUA_TNUMBER, LUA_TSTRING, LUA_TTABLE, or LUA_TNIL */
	short		luaCompleted;  /* set by async callback, checked by process() pass 2 */
	int			pcalRef;       /* luaL_ref key for compiled PCAL chunk */
	short		stateReloaded; /* force changed flags true after state reload */
	bool        my_state;
	bool        warnedSharedReload; /* one-time warning latch: RELO on a shared state */
	bool        warnedAliasCollision; /* one-time warning latch: description-field alias rejected */
} rpvtStruct;


/*
 * Whether desc is usable as an alias global name: a non-empty, valid Lua
 * identifier ([A-Za-z_][A-Za-z0-9_]*) that is neither a Lua reserved word
 * nor one of the canonical globals the record already sets (A..J, AA..JJ,
 * self). Canonical and keyword rejections keep an alias from shadowing a
 * name scripts rely on or creating an unreferenceable global; both are
 * silent (prose descriptions are expected to fail this test).
 */
static bool isLuaIdentifier(const char* desc)
{
	if (desc == NULL || desc[0] == '\0')    { return false; }

	if (!(isalpha((unsigned char) desc[0]) || desc[0] == '_'))    { return false; }

	for (const char* c = desc + 1; *c != '\0'; c++)
	{
		if (!(isalnum((unsigned char) *c) || *c == '_'))    { return false; }
	}

	for (unsigned i = 0; i < sizeof(LUA_KEYWORDS) / sizeof(LUA_KEYWORDS[0]); i++)
	{
		if (strcmp(desc, LUA_KEYWORDS[i]) == 0)    { return false; }
	}

	for (unsigned i = 0; i < NUM_ARGS; i++)
	{
		if (strcmp(desc, NUM_NAMES[i]) == 0)    { return false; }
	}

	for (unsigned i = 0; i < STR_ARGS; i++)
	{
		if (strcmp(desc, STR_NAMES[i]) == 0)    { return false; }
	}

	if (strcmp(desc, "self") == 0)    { return false; }

	return true;
}

/*
 * Reports a one-time (per record) warning that a description-field alias
 * was rejected, latched via rpvt->warnedAliasCollision so repeated
 * processing does not spam the log.
 */
static void warnAliasRejected(luascriptRecord* record, const char* reason,
                              const char* name)
{
	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	if (pvt->warnedAliasCollision)    { return; }

	errlogPrintf("%s: input description '%s' not used as an alias global: "
	             "%s.\n", record->name, name, reason);
	pvt->warnedAliasCollision = true;
}

/*
 * If desc is a valid alias name and not already claimed this cycle, set a
 * global of that name to the value on the top of the stack (a copy; the
 * caller's value is left in place) and record the claim. A collision with
 * a canonical global or an already-claimed name is rejected with a
 * one-time warning. Returns with the stack unchanged.
 */
static void setAliasGlobal(luascriptRecord* record, lua_State* state,
                           const char* desc, AliasClaims* claims)
{
	if (desc == NULL || desc[0] == '\0')    { return; }

	/* A non-identifier description is the normal case for prose text --
	 * silently not an alias. A collision with a canonical name looks like
	 * an attempt at aliasing, so warn. */
	if (!isLuaIdentifier(desc))
	{
		bool canonical = (strcmp(desc, "self") == 0);
		for (unsigned i = 0; !canonical && i < NUM_ARGS; i++)
		{
			if (strcmp(desc, NUM_NAMES[i]) == 0)    { canonical = true; }
		}
		for (unsigned i = 0; !canonical && i < STR_ARGS; i++)
		{
			if (strcmp(desc, STR_NAMES[i]) == 0)    { canonical = true; }
		}

		if (canonical)
		{
			warnAliasRejected(record, "it collides with a built-in global", desc);
		}

		return;
	}

	for (int i = 0; i < claims->count; i++)
	{
		if (strcmp(desc, claims->names[i]) == 0)
		{
			warnAliasRejected(record, "a field earlier in the record already "
			                  "claimed that name", desc);
			return;
		}
	}

	lua_pushvalue(state, -1);
	lua_setglobal(state, desc);

	strncpy(claims->names[claims->count], desc, DESC_SIZE - 1);
	claims->names[claims->count][DESC_SIZE - 1] = '\0';
	claims->count++;
}


extern "C"
{

rset luascriptRSET =
{
	RSETNUMBER,
	NULL,
	NULL,
	RECSUPFUN_CAST (init_record),
	RECSUPFUN_CAST (process),
	RECSUPFUN_CAST (special),
	NULL,
	NULL,
	NULL,
	NULL,
	RECSUPFUN_CAST (get_units),
	RECSUPFUN_CAST (get_precision),
	NULL,
	NULL,
	NULL,
	RECSUPFUN_CAST (get_graphic_double),
	RECSUPFUN_CAST (get_control_double),
	RECSUPFUN_CAST (get_alarm_double),
};

epicsExportAddress(rset, luascriptRSET);

}

static void logError(luascriptRecord* record)
{
	const char* msg = lua_tostring((lua_State*) record->state, -1);
	std::string err(msg ? msg : "unknown error");
	lua_pop((lua_State*) record->state, 1);


	/* Lua error messages have the form "chunkname:line: message". Strip
	 * the "chunkname:" prefix, leaving "line: message". Find the colon
	 * that precedes the line number (the first ':' followed by digits),
	 * rather than the first colon overall -- a chunk name may itself
	 * contain a colon (e.g. an "@C:\path" file on Windows), which the
	 * naive first-colon split would truncate mid-path. */
	for (size_t i = 0; i + 1 < err.size(); i += 1)
	{
		if (err[i] == ':' && isdigit((unsigned char) err[i + 1]))
		{
			err.erase(0, i + 1);
			break;
		}
	}

	errlogPrintf("Calling %s resulted in error: %s\n", record->call, err.c_str());

	strncpy(record->err, err.c_str(), sizeof(record->err) - 1);
	record->err[sizeof(record->err) - 1] = '\0';
	db_post_events(record, &record->err, DBE_VALUE);
}

static bool isLink(int index)
{
	return (index == luascriptRecordOUT || (index >= luascriptRecordINPA && index <= luascriptRecordINJJ));
}

/*
 * Parses the CODE field for a file name and given function
 * assuming a style of "@filename function()"
 */
static std::pair<std::string, std::string> parseCode(std::string& input)
{
	if (input.empty() || input.at(0) != '@')    { return std::make_pair("", input); }

	/* A space separates the name of the file and the function call */
	size_t split = input.find(" ");

	/* No function found */
	if (split == std::string::npos)      { return std::make_pair(input, ""); }

	std::string filename = input.substr(1, split - 1);
	std::string function = input.substr(split + 1, std::string::npos);

	return std::make_pair(filename, function);
}


/*
 * Checks if a given name is either a filename or a name of an
 * already created state. Creates a new state from a found
 * file, or loads the named state.
 */
static int getState(luascriptRecord* record, std::string name)
{
	if (! name.empty() && luaLocateFile(name).empty())
	{
		record->state = luaGetState(name.c_str());
		((rpvtStruct*) record->rpvt)->my_state = false;
		return 0;
	}

	record->state = luaCreateState();
	((rpvtStruct*) record->rpvt)->my_state = true;

	if (name.empty())    { return 0; }

	long status = luaLoadScript((lua_State*) record->state, name.c_str());

	if (status)
	{
		errlogPrintf("Error loading filename: %s, see ERR field\n", name.c_str());
		logError(record);
		return -1;
	}

	return 0;
}


/*
 * reloadInPlace -- handle a reload of an owned state that has since been
 * shared via a name, WITHOUT swapping it for a fresh state. Swapping
 * would orphan every other user that reached the state through the name.
 *
 * A shared state is kept live and intact: its globals persist across
 * reloads, which is the whole purpose of sharing (both inline CODE and
 * DTYP device support rely on the shared state carrying data between
 * processings). We therefore do NOT re-run the script file here -- doing
 * so would reset the shared top-level globals out from under every other
 * user on every process. The reload reduces to re-marking stateReloaded
 * so the record's change-detection (PCAL "_X"/changed) behaves as it does
 * for a normal reload. Picking up on-disk file edits requires FRLD/CODE
 * re-entry on a private (unshared) state.
 *
 * A reload was requested (RELO/FRLD) but cannot swap the state, which is
 * a surprising demotion -- warn once per record so the behavior is
 * discoverable, without alarming the record (it is still working) or
 * spamming the log on every RELO=Always process.
 */
static int reloadInPlace(luascriptRecord* record)
{
	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	if (! pvt->warnedSharedReload)
	{
		errlogPrintf("%s: state reload requested but the Lua state is shared "
		             "(named via luaNameState); reloading in place without "
		             "swapping so other users are not stranded. Shared-state "
		             "globals persist across reloads.\n",
		             record->name);
		pvt->warnedSharedReload = true;
	}

	pvt->stateReloaded = 1;
	return 0;
}

/*
 * Initializes/Reinitializes Lua state according to the CODE field
 */
static int initState(luascriptRecord* record)
{
	/* Clear existing errors (only post if there was a previous error) */
	if (record->err[0] != '\0')
	{
		memset(record->err, 0, sizeof(record->err));
		db_post_events(record, &record->err, DBE_VALUE);
	}

	std::string code(record->code);
	std::string pcode(record->pcode);

	/* Parse for filenames and functions */
	std::pair<std::string, std::string> curr = parseCode(code);
	std::pair<std::string, std::string> prev = parseCode(pcode);

	strncpy(record->call, curr.second.c_str(), CODE_SIZE - 1);
	record->call[CODE_SIZE - 1] = '\0';
	strncpy(record->pcode, record->code, CODE_SIZE - 1);
	record->pcode[CODE_SIZE - 1] = '\0';

	if (record->relo == luascriptRELO_NewFile)
	{
		if (curr.first == prev.first && record->state != NULL)    { return 0; }
	}

	/* If we own a state that has since been named (shared), a reload must
	 * stay on the same lua_State: swapping it would orphan every other
	 * user that reached the state via the name. Reload in place instead.
	 *
	 * This applies only while the CODE still targets this owned state --
	 * inline CODE (empty filename) or a file-based script (the filename
	 * resolves to a file). If the CODE was edited to point at a DIFFERENT
	 * named state (filename that is neither empty nor a file), fall
	 * through to the normal path so the record re-binds correctly; the
	 * old shared state keeps living on its own named reference. */
	if (((rpvtStruct*) record->rpvt)->my_state == true &&
	    record->state != NULL &&
	    luaStateIsNamed((lua_State*) record->state) &&
	    (curr.first.empty() || !luaLocateFile(curr.first).empty()))
	{
		return reloadInPlace(record);
	}

	if (((rpvtStruct*) record->rpvt)->my_state == true && record->state != NULL)   { luaStateUnref((lua_State*) record->state); }

	/* The old state is being discarded, taking its registry (and the
	 * compiled PCAL chunk) with it. pcalRef is a ref number valid only in
	 * that state; reset it so compilePcal() on the fresh state does not
	 * luaL_unref a stale number into the new state's registry. */
	((rpvtStruct*) record->rpvt)->pcalRef = LUA_NOREF;

	((rpvtStruct*) record->rpvt)->stateReloaded = 1;

	return getState(record, curr.first);
}

static long getFieldInfo(DBLINK* field, short* field_type, long* elements)
{
	dbAddr  Addr;
	dbAddr* pAddr = &Addr;

	if (field->type == CA_LINK)
	{
		*field_type = dbCaGetLinkDBFtype(field);
		dbCaGetNelements(field, elements);
	}
	else if (field->type ==  DB_LINK)
	{
		*field_type = DBR_STRING;

		long status = dbNameToAddr(field->value.pv_link.pvname, pAddr);

		if (status)    { return status; }

		*field_type = pAddr->field_type;
		*elements   = pAddr->no_elements;
	}

	return 0;
}


/*
 * Grabs the new values of every numerical input link and
 * pushes the result to the lua stack.
 */
static long loadNumbers(luascriptRecord* record, AliasClaims* claims)
{
	lua_State* state = (lua_State*) record->state;

	DBLINK* field = &record->inpa;
	double* value = &record->a;
	char*   desc  = record->adsc;

	long status = 0;

	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	for (unsigned index = 0; index < NUM_ARGS; index += 1)
	{
		double prev = *value;

		long newStatus = dbGetLink(field, DBR_DOUBLE, value, 0, 0);

		if (!status)    { status = newStatus; }

		/* Set changed flag (force true after state reload) */
		lua_pushboolean(state, pvt->stateReloaded || fabs(*value - prev) > 0.0);
		lua_setglobal(state, CHANGED_NUM_NAMES[index]);

		lua_pushnumber(state, *value);
		setAliasGlobal(record, state, desc, claims);
		lua_setglobal(state, NUM_NAMES[index]);

		field++;
		value++;
		desc += DESC_SIZE;
	}

	return status;
}


/*
 * Pull elements number of values from a multi-element link,
 * put them into a lua table, and then put the table onto
 * the stack.
 */
template <typename T>
static int createTable(lua_State* state, DBLINK* field, short field_type, long* elements, TableOutput output_type)
{
	T *data = new T[*elements];
	int status = dbGetLink(field, field_type, data, 0, elements);

	if (status) { delete[] data; return status; }

	lua_createtable(state, *elements, 0);
	
	for (int elem = 0; elem < *elements; elem += 1)
	{
		if (output_type == Integers)         { lua_pushinteger(state, data[elem]); }
		else if (output_type == Characters)  
		{ 
			char char_out[2] = { '\0' };
			char_out[0] = data[elem];
			lua_pushstring(state, char_out); 
		}
		else                                 { lua_pushnumber(state, data[elem]); }

		lua_rawseti(state, -2, elem + 1);
	}

	delete[] data;
	return 0;
}


/*
 * Converts a lua table into a generated array of basic elements
 * so that it can be written to an epics PV.
 *
 * Typing rules:
 *   - The element category (numeric vs string) is taken from the first
 *     element. A first element that is neither a number/boolean nor a
 *     string yields no array (NULL).
 *   - Numeric arrays use an integer buffer only if EVERY element is an
 *     integer (booleans count as integers); otherwise the array is
 *     promoted to double, so a mix like {1, 2.5, 3} is not silently
 *     truncated to integers.
 *   - The array ends at the first nil (standard Lua sequence
 *     semantics); #t is not trusted, since it is undefined for tables
 *     with holes.
 *   - Non-number elements in a numeric array are coerced via
 *     lua_tonumber (0 if not convertible).
 *
 * String tables are converted to a DBF_STRING array (ATYP = String):
 * a contiguous char[count * MAX_STRING_SIZE] buffer, one fixed-width
 * slot per element (each truncated to MAX_STRING_SIZE-1 chars). This
 * matches how EPICS represents string arrays (dbValueSize(DBF_STRING)
 * == MAX_STRING_SIZE) and is written to string outputs by luaSoft.c.
 *
 * The table is expected at the top of the stack.
 */
static void* convertTable(lua_State* state, int* generated_size, epicsEnum16* arraytype)
{
	/* Determine the element category from the first element. */
	lua_geti(state, -1, 1);
	int first_type = lua_type(state, -1);
	lua_pop(state, 1);

	if (first_type == LUA_TNUMBER || first_type == LUA_TBOOLEAN)
	{
		/* Pass 1: find the contiguous length (stop at first nil) and
		 * decide integer vs double (promote if any non-integer). */
		int count = 0;
		bool all_integer = true;

		while (true)
		{
			lua_geti(state, -1, count + 1);
			int t = lua_type(state, -1);

			if (t == LUA_TNIL)    { lua_pop(state, 1); break; }

			if (t == LUA_TNUMBER && ! lua_isinteger(state, -1))    { all_integer = false; }
			/* booleans and other coercible values count as integers */

			lua_pop(state, 1);
			count += 1;
		}

		/* Pass 2: allocate and fill. */
		if (all_integer)
		{
			int* output = new int[count > 0 ? count : 1];
			*generated_size = sizeof(int) * count;
			*arraytype = luascriptAVALType_Integer;

			for (int index = 0; index < count; index += 1)
			{
				lua_geti(state, -1, index + 1);
				output[index] = (int) lua_tonumber(state, -1);
				lua_pop(state, 1);
			}

			return output;
		}
		else
		{
			double* output = new double[count > 0 ? count : 1];
			*generated_size = sizeof(double) * count;
			*arraytype = luascriptAVALType_Double;

			for (int index = 0; index < count; index += 1)
			{
				lua_geti(state, -1, index + 1);
				output[index] = lua_tonumber(state, -1);
				lua_pop(state, 1);
			}

			return output;
		}
	}
	else if (first_type == LUA_TSTRING)
	{
		/* Count contiguous (non-nil) elements. */
		int count = 0;

		while (true)
		{
			lua_geti(state, -1, count + 1);
			int t = lua_type(state, -1);
			lua_pop(state, 1);

			if (t == LUA_TNIL)    { break; }
			count += 1;
		}

		/* DBF_STRING array: one fixed-width MAX_STRING_SIZE slot per
		 * element (zero-filled so unused bytes are NUL). */
		int slots = (count > 0) ? count : 1;
		char* output = new char[slots * MAX_STRING_SIZE];
		memset(output, 0, slots * MAX_STRING_SIZE);
		*generated_size = MAX_STRING_SIZE * count;
		*arraytype = luascriptAVALType_String;

		for (int index = 0; index < count; index += 1)
		{
			lua_geti(state, -1, index + 1);
			const char* s = lua_tostring(state, -1);   /* NULL for non-string/number */
			if (s != NULL)
			{
				strncpy(&output[index * MAX_STRING_SIZE], s, MAX_STRING_SIZE - 1);
				output[index * MAX_STRING_SIZE + (MAX_STRING_SIZE - 1)] = '\0';
			}
			lua_pop(state, 1);
		}

		return output;
	}

	*generated_size = 0;
	return NULL;
}

static long loadStrings(luascriptRecord* record, AliasClaims* claims)
{
	lua_State* state = (lua_State*) record->state;
	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	DBLINK* field = &record->inaa;

	char*   strvalue = (char*) record->aa;
	char**  prev_str = (char**) &record->paa;
	char*   desc     = record->aadn;

	long status = 0;

	for (unsigned index = 0; index < STR_ARGS; index += 1)
	{
		short field_type = 0;
		long elements = 1;

		long newStatus = getFieldInfo(field, &field_type, &elements);

		if (newStatus)
		{
			if (!status)    { status = newStatus; }
			field++;
			prev_str++;
			strvalue += STRING_SIZE;
			desc += DESC_SIZE;
			continue;
		}

		long linkStatus = 0;
		int changed = 1;  /* default: assume changed (for table inputs) */

		switch(dbf_to_lua_type(field_type))
		{
			case DB_LUA_ENUM:
			case DB_LUA_STRING:
			{
				// Use AA .. JJ if INAA..INJJ are empty
				if ( field->type == CONSTANT )
				{
					char tempstr[STRING_SIZE] = { '\0' };
					strncpy(tempstr, strvalue, STRING_SIZE - 1);
					tempstr[STRING_SIZE - 1] = '\0';
					changed = pvt->stateReloaded ? 1 : 0;
 					lua_pushstring(state, tempstr);
 					break;
				}

				if (elements > 1)
				{
					/* String array: create a Lua table of strings */
					/* changed stays 1 (always true for table inputs) */
					char* buf = new char[elements * MAX_STRING_SIZE];
					linkStatus = dbGetLink(field, DBR_STRING, buf, 0, &elements);
					if (!linkStatus)
					{
						lua_createtable(state, elements, 0);
						for (long i = 0; i < elements; i++)
						{
							lua_pushstring(state, &buf[i * MAX_STRING_SIZE]);
							lua_rawseti(state, -2, i + 1);
						}
					}
					delete[] buf;
				}
				else
				{
					/* Single string */
					char tempstr[STRING_SIZE] = { '\0' };
					linkStatus = dbGetLink(field, DBR_STRING, tempstr, 0, &elements);

					if (!linkStatus)
					{
						changed = pvt->stateReloaded || (strcmp(tempstr, strvalue) != 0);
						memcpy(strvalue, tempstr, STRING_SIZE);
						lua_pushstring(state, tempstr);
					}
				}

				break;
			}
			
			case DB_LUA_CHAR:
			{
				if (field_type == DBF_CHAR && elements > 1)  /* DBF_CHAR array: read as string */
				{
					char* buf = new char[elements + 1];
					linkStatus = dbGetLink(field, DBR_CHAR, buf, 0, &elements);
					if (!linkStatus)
					{
						buf[elements] = '\0';
						lua_pushstring(state, buf);
						
					/* Detect change before updating strvalue */
					changed = pvt->stateReloaded || (strcmp(buf, strvalue) != 0);
						
						/* Update strvalue for monitoring/change detection */
						strncpy(strvalue, buf, STRING_SIZE - 1);
						strvalue[STRING_SIZE - 1] = '\0';
					}
					delete[] buf;
				}
				else if (field_type == DBF_CHAR)  /* DBF_CHAR scalar */
				{
					/* Table output -- changed stays 1 */
					linkStatus = createTable<epicsInt8>(state, field, DBR_CHAR, &elements, Characters);
				}
				else  /* DBF_UCHAR */
				{
					/* Table output -- changed stays 1 */
					linkStatus = createTable<epicsUInt8>(state, field, DBR_CHAR, &elements, Integers);
				}
				break;
			}

			case DB_LUA_INTEGER:
			{
				/* Table output -- changed stays 1.
				 *
				 * The createTable<T> buffer element type MUST match the
				 * DBR_* request type's size, or dbGetLink overruns the
				 * buffer (e.g. DBR_LONG writes 4-byte ints). Use DBF_*
				 * macros rather than raw enum values: the dbFldTypes.h
				 * numbering shifted between 3.15 and 7.0 (INT64/UINT64
				 * inserted), so hard-coded integers are version-wrong.
				 *
				 * Note: DBF_ULONG values > INT32_MAX may wrap when read
				 * via DBR_LONG. Pre-existing limitation, left as-is. */
				if (field_type == DBF_SHORT)
					linkStatus = createTable<epicsInt16>(state, field, DBR_SHORT, &elements, Integers);
				else if (field_type == DBF_USHORT)
					linkStatus = createTable<epicsUInt16>(state, field, DBR_SHORT, &elements, Integers);
				else if (field_type == DBF_LONG)
					linkStatus = createTable<epicsInt32>(state, field, DBR_LONG, &elements, Integers);
				else                       /* DBF_ULONG */
					linkStatus = createTable<epicsUInt32>(state, field, DBR_LONG, &elements, Integers);
				break;
			}

			case DB_LUA_DOUBLE:
			{
				/* Table output -- changed stays 1. Match buffer type to
				 * the DBR_* request size (see note above).
				 *
				 * On 7.0, DBF_INT64/UINT64 also map here (via
				 * dbf_to_lua_type) and are read as double, which may lose
				 * precision for very large magnitudes -- acceptable, as
				 * Lua numbers are doubles. */
				if (field_type == DBF_FLOAT)
					linkStatus = createTable<epicsFloat32>(state, field, DBR_FLOAT, &elements, Numbers);
				else                       /* DBF_DOUBLE, DBF_INT64, DBF_UINT64 */
					linkStatus = createTable<epicsFloat64>(state, field, DBR_DOUBLE, &elements, Numbers);
				break;
			}

			default:
				linkStatus = -1;
				break;
		}

		/* Set the changed flag global */
		lua_pushboolean(state, changed);
		lua_setglobal(state, CHANGED_STR_NAMES[index]);

		if (!linkStatus)
		{
			setAliasGlobal(record, state, desc, claims);
			lua_setglobal(state, STR_NAMES[index]);
		}
		if (!status)        { status = linkStatus; }

		field++;
		prev_str++;
		strvalue += STRING_SIZE;
		desc += DESC_SIZE;
	}

	lua_pushstring(state, record->name);
	lua_setglobal(state, "self");

	return status;
}


static void checkLinks(luascriptRecord* record)
{
	dbAddr address;
	dbAddr* paddress = &address;

	DBLINK* field = &record->inpa;
	unsigned short* valid = &record->inav;
	double* value = &record->a;

	int isCaLink = 0;
	int isCaLinkNc = 0;
	int isString;
	int linkWorks;

	char tmpstr[100];

	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	for (unsigned index = 0; index < NUM_ARGS + STR_ARGS + 1; index += 1)
	{
		if (field->type == CA_LINK)
		{
			isCaLink = 1;
			isString = 0;
			linkWorks = 0;

			if (dbCaIsLinkConnected(field))
			{
				if (index >= NUM_ARGS && index < NUM_ARGS + STR_ARGS)
				{
					isString = 1;
					long status = dbGetLink(field, DBR_STRING, tmpstr, 0, 0);

					if (RTN_SUCCESS(status))
					{
						linkWorks = 1;
					}
				}
			}

			if (dbCaIsLinkConnected(field) && (isString == linkWorks))
			{
				if (*valid == luascriptINAV_EXT_NC)
				{
					if (!dbNameToAddr(field->value.pv_link.pvname, paddress))
					{
						*valid = luascriptINAV_LOC;
					}
					else
					{
						*valid = luascriptINAV_EXT;
					}

					db_post_events(record, valid, DBE_VALUE);
				}

				if (field == &record->out)
				{
					pvt->outlink_field_type = dbCaGetLinkDBFtype(field);
				}
			}
			else
			{
				if (*valid == luascriptINAV_EXT_NC)
				{
					isCaLinkNc = 1;
				}
				else if (*valid == luascriptINAV_EXT)
				{
					*valid = luascriptINAV_EXT_NC;
					db_post_events(record, valid, DBE_VALUE);
					isCaLinkNc = 1;
				}

				if (field == &record->out)    { pvt->outlink_field_type = DBF_NOACCESS; }
			}
		}

		field++;
		valid++;
		value++;
	}

	if      (isCaLinkNc)    { pvt->caLinkStat = CA_LINKS_NOT_OK; }
	else if (isCaLink)      { pvt->caLinkStat = CA_LINKS_ALL_OK; }
	else                    { pvt->caLinkStat = NO_CA_LINKS; }

	if (!pvt->wd_id_1_LOCK && isCaLinkNc)
	{
		pvt->wd_id_1_LOCK = 1;
		callbackRequestDelayed(&pvt->checkLinkCb, .5);
	}
}


static void checkLinksCallback(CALLBACK* callback)
{
	luascriptRecord* record;
	void* temp;

	callbackGetUser(temp, callback);
	record = (luascriptRecord*) temp;

	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	if (!interruptAccept)
	{
		pvt->wd_id_1_LOCK = 1;
		callbackRequestDelayed(&pvt->checkLinkCb, .5);
	}
	else
	{
		dbScanLock((struct dbCommon*) record);
		pvt->wd_id_1_LOCK = 0;
		checkLinks(record);
		dbScanUnlock((struct dbCommon*) record);
	}
}


static long setLinks(luascriptRecord* record)
{
	dbAddr address;
	dbAddr* paddress = &address;

	DBLINK* field = &record->inpa;
	unsigned short* valid = &record->inav;
	double* value = &record->a;

	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	for (unsigned index = 0; index < NUM_ARGS + STR_ARGS + 1; index += 1)
	{
		if (dbLinkIsConstant(field))
		{
			if (index < NUM_ARGS)
			{
				recGblInitConstantLink(field, DBF_DOUBLE, value);
				db_post_events(record, value, DBE_VALUE);
			}

			*valid = luascriptINAV_CON;
		}
		else if (dbLinkIsVolatile(field))
		{
			if (dbIsLinkConnected(field))
			{
				*valid = luascriptINAV_EXT; }
			else
			{
				*valid = luascriptINAV_EXT_NC;
				pvt->caLinkStat = CA_LINKS_NOT_OK;
			}
		}
		else
		{
			*valid = luascriptINAV_LOC;
		}

		db_post_events(record, valid, DBE_VALUE);

		field++;
		valid++;
		value++;
	}

	callbackSetCallback(checkLinksCallback, &pvt->checkLinkCb);
	callbackSetPriority(0, &pvt->checkLinkCb);
	callbackSetUser(record, &pvt->checkLinkCb);
	pvt->wd_id_1_LOCK = 0;

	if (pvt->caLinkStat == CA_LINKS_NOT_OK)
	{
		callbackRequestDelayed(&pvt->checkLinkCb, 1.0);
		pvt->wd_id_1_LOCK = 1;
	}

	return 0;
}


static long init_record(dbCommon* common, int pass)
{
	luascriptRecord* record = (luascriptRecord*) common;

	if (pass == 0)
	{
		record->pcode = (char *) calloc(CODE_SIZE, sizeof(char));
		record->call = (char *) calloc(CODE_SIZE, sizeof(char));
		record->rpvt = (void *) calloc(1, sizeof(struct rpvtStruct));
		((rpvtStruct*) record->rpvt)->luaError = 0;
		((rpvtStruct*) record->rpvt)->luaCompleted = 0;
		((rpvtStruct*) record->rpvt)->pcalRef = LUA_NOREF;
		((rpvtStruct*) record->rpvt)->stateReloaded = 1;
		((rpvtStruct*) record->rpvt)->warnedAliasCollision = false;
		callbackSetCallback(luaExecCallback, &((rpvtStruct*) record->rpvt)->luaExecCb);
		callbackSetUser(record, &((rpvtStruct*) record->rpvt)->luaExecCb);

		int index;
		char** init_str = (char**) &record->paa;

		for (index = 0; index < STR_ARGS; index += 1)
		{
			*init_str  = (char *) calloc(STRING_SIZE, sizeof(char));
			init_str++;
		}

		if (initState(record))    { return -1; }

		compilePcal(record);

		return 0;
	}

	setLinks(record);

	record->lalm = record->val;
	record->alst = record->val;
	record->mlst = record->val;

	return 0;
}

static bool checkValUpdate(luascriptRecord* record)
{
	double val = record->val;
	double pval = record->pval;

	switch (record->oopt)
	{
		case luascriptOOPT_Every_Time:
			return true;

		case luascriptOOPT_On_Change:
			return (fabs(pval - val) > 0.0);

		case luascriptOOPT_When_Zero:
			return !val;

		case luascriptOOPT_When_Non_zero:
			return (bool) val;

		case luascriptOOPT_Transition_To_Zero:
			return (val == 0 && pval != 0);

		case luascriptOOPT_Transition_To_Non_zero:
			return (val != 0 && pval == 0);

		case luascriptOOPT_Never:
			return false;
	}

	return false;
}


static bool checkSvalUpdate(luascriptRecord* record)
{
	std::string curr(record->sval);

	std::string prev;

	if (record->psvl)    { prev = std::string(record->psvl); }
	else                 { prev = std::string(""); }

	switch (record->oopt)
	{
		case luascriptOOPT_Every_Time:
			return true;

		case luascriptOOPT_On_Change:
			return (prev != curr);

		case luascriptOOPT_When_Zero:
			return curr.empty();

		case luascriptOOPT_When_Non_zero:
			return !curr.empty();

		case luascriptOOPT_Transition_To_Zero:
			return (!prev.empty() && curr.empty());

		case luascriptOOPT_Transition_To_Non_zero:
			return (prev.empty() && !curr.empty());

		case luascriptOOPT_Never:
			return false;
	}

	return false;
}

static bool checkAvalUpdate(luascriptRecord* record)
{
	if (record->aval == NULL) { return false; }

	bool definitely_changed = (record->pavl == NULL) || (record->pasz != record->asiz);

	switch (record->oopt)
	{
		case luascriptOOPT_Every_Time:
			return true;

		case luascriptOOPT_On_Change:
			return (definitely_changed || memcmp(record->pavl, record->aval, record->asiz));

		case luascriptOOPT_When_Zero:
			return (record->asiz == 0);

		case luascriptOOPT_When_Non_zero:
			return (record->asiz != 0);

		case luascriptOOPT_Transition_To_Zero:
			return ((record->pasz != 0) && (record->asiz == 0));

		case luascriptOOPT_Transition_To_Non_zero:
			return ((record->pasz == 0) && (record->asiz != 0));

		case luascriptOOPT_Never:
			return false;
	}

	return false;
}

/*
 * compilePcal -- compile the PCAL expression and store the
 * compiled chunk in the Lua registry. Wraps the bare expression
 * as "return (expr)" to make it a valid Lua chunk.
 */
static void compilePcal(luascriptRecord* record)
{
	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;
	lua_State* state = (lua_State*) record->state;

	/* Free any existing compiled chunk */
	if (pvt->pcalRef != LUA_NOREF)
	{
		luaL_unref(state, LUA_REGISTRYINDEX, pvt->pcalRef);
		pvt->pcalRef = LUA_NOREF;
	}

	if (record->pcal[0] == '\0' || state == NULL)    { return; }

	/* Wrap the bare expression: "return (expr)" */
	std::string chunk = std::string("return (") + record->pcal + ")";

	int status = luaL_loadbuffer(state, chunk.c_str(), chunk.size(), "=pcal");

	if (status == LUA_OK)
	{
		pvt->pcalRef = luaL_ref(state, LUA_REGISTRYINDEX);
	}
	else
	{
		/* Compilation error -- log to ERR field */
		const char* msg = lua_tostring(state, -1);
		std::string err(msg ? msg : "PCAL compile error");
		errlogPrintf("%s PCAL compile error: %s\n", record->name, err.c_str());
		strncpy(record->err, err.c_str(), sizeof(record->err) - 1);
		record->err[sizeof(record->err) - 1] = '\0';
		db_post_events(record, &record->err, DBE_VALUE);
		lua_pop(state, 1);
	}
}


static void writeValue(luascriptRecord* record)
{
	ScriptDSET* pluascriptDSET = (ScriptDSET*) record->dset;

	if (!pluascriptDSET || !pluascriptDSET->write)
	{
		errlogPrintf("%s DSET write does not exist\n", record->name);
		recGblSetSevr(record, SOFT_ALARM, INVALID_ALARM);
		return;
	}

	pluascriptDSET->write(record);
}


/*
 * executeLua -- compile and execute the Lua code in record->call.
 * Sets pvt->luaError to 1 on failure, 0 on success.
 * On success, the return value is left on the Lua stack.
 */
static void executeLua(luascriptRecord* record)
{
	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;
	lua_State* state = (lua_State*) record->state;

	pvt->luaError = 0;

	lua_pushstring(state, (const char*) record->call);
	int status = luaAddReturn(state);

	if (status != LUA_OK)
	{
		size_t len;
		const char *buffer = lua_tolstring(state, 1, &len);
		status = luaL_loadbuffer(state, buffer, len, "=stdin");

		if (luaIncomplete(state, status))
		{
			logError(record);
			recGblSetSevr(record, CALC_ALARM, INVALID_ALARM);
			pvt->luaError = 1;
			return;
		}
		else if (status != LUA_OK)
		{
			logError(record);
			lua_pop(state, 1);
			recGblSetSevr(record, CALC_ALARM, INVALID_ALARM);
			pvt->luaError = 1;
			return;
		}
	}

	lua_remove(state, 1);
	status = lua_pcall(state, 0, 1, 0);

	if (status)
	{
		logError(record);
		recGblSetSevr(record, CALC_ALARM, INVALID_ALARM);
		pvt->luaError = 1;
	}
}

/*
 * handleResults -- extract the Lua return value and store
 * in record fields (VAL, SVAL, or AVAL).
 * Must be called after executeLua with the return value on the stack.
 */
static void handleResults(luascriptRecord* record)
{
	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;
	lua_State* state = (lua_State*) record->state;

	pvt->luaReturnType = LUA_TNIL;

	if (pvt->luaError)    { lua_settop(state, 0); return; }

	int top = lua_gettop(state);

	if (top > 0)
	{
		int rettype = lua_type(state, -1);
		pvt->luaReturnType = rettype;

		if (rettype == LUA_TNUMBER)
		{
			record->pval = record->val;
			record->val = lua_tonumber(state, -1);
			record->udf = isnan(record->val);
		}
		else if (rettype == LUA_TBOOLEAN)
		{
			/* lua_tonumber on a boolean returns 0 for both true and
			 * false; use lua_toboolean so true -> 1, false -> 0. */
			record->pval = record->val;
			record->val = lua_toboolean(state, -1) ? 1.0 : 0.0;
			record->udf = FALSE;
		}
		else if (rettype == LUA_TSTRING)
		{
			strncpy(record->psvl, record->sval, sizeof(record->psvl) - 1);
			record->psvl[sizeof(record->psvl) - 1] = '\0';
			strncpy(record->sval, lua_tostring(state, -1), sizeof(record->sval) - 1);
			record->sval[sizeof(record->sval) - 1] = '\0';
			record->udf = FALSE;
		}
		else if (rettype == LUA_TTABLE)
		{
			if (record->pavl != NULL)
			{
				if (record->patp == luascriptAVALType_Integer)       { delete [] ((int*) record->pavl); }
				else if (record->patp == luascriptAVALType_Double)   { delete [] ((double*) record->pavl); }
				else if (record->patp == luascriptAVALType_Char)     { delete [] ((char*) record->pavl); }
				else if (record->patp == luascriptAVALType_String)   { delete [] ((char*) record->pavl); }
			}

			record->pavl = record->aval;
			record->pasz = record->asiz;
			record->patp = record->atyp;

			record->aval = convertTable(state, &record->asiz, &record->atyp);
			record->udf = FALSE;
		}

		lua_pop(state, 1);
	}

	lua_settop(state, 0);
}

/*
 * execOutput -- check the output execution option (OOPT) and
 * IVOA, then write to the output link if appropriate.
 */
static void execOutput(luascriptRecord* record)
{
	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	if (pvt->luaError)
	{
		/* Script failed -- check IVOA */
		switch (record->ivoa)
		{
			case menuIvoaDon_t_drive_outputs:
				return;

			case menuIvoaSet_output_to_IVOV:
				record->val = record->ivov;
				record->udf = FALSE;
				writeValue(record);
				return;

			case menuIvoaContinue_normally:
			default:
				break;
		}
	}
	else
	{
		/* Script succeeded -- check OOPT based on return type */
		int doOutput = 0;

		switch (pvt->luaReturnType)
		{
			case LUA_TBOOLEAN:
			case LUA_TNUMBER:
				doOutput = checkValUpdate(record);
				break;
			case LUA_TSTRING:
				doOutput = checkSvalUpdate(record);
				break;
			case LUA_TTABLE:
				doOutput = checkAvalUpdate(record);
				break;
			default:
				break;
		}

		if (doOutput)    { writeValue(record); }
	}
}

/*
 * luaExecCallback -- EPICS callback function for async Lua execution.
 * Runs the Lua code under the Lua mutex, then calls dbProcess to
 * complete record processing under dbScanLock.
 */
static void luaExecCallback(CALLBACK* cb)
{
	void* vrecord;
	callbackGetUser(vrecord, cb);
	luascriptRecord* record = (luascriptRecord*) vrecord;
	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	/* Run the Lua work under the per-state lock, then RELEASE it before
	 * taking dbScanLock. Holding the Lua lock across dbScanLock would
	 * invert the lock order used everywhere else (scanLock -> luaState)
	 * and create an AB-BA deadlock, especially now that the lock is
	 * shared per-state across records/device-support. */
	{
		LuaStateGuard guard((lua_State*) record->state);

		executeLua(record);
		handleResults(record);

		pvt->luaCompleted = 1;
	}

	dbScanLock((dbCommon*) record);
	record->pact = FALSE;
	dbProcess((dbCommon*) record);
	dbScanUnlock((dbCommon*) record);
}

static long process(dbCommon* common)
{
	luascriptRecord* record = (luascriptRecord*) common;

	/* No need to process if there's no code */
	if (record->code[0] == '\0')    { return 0; }

	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	if (pvt->luaCompleted)
	{
		/* ---- PASS 2: Async Lua execution completed ----
		 *
		 * The Lua work already ran (and its results were stored into
		 * record fields) in the async callback. The finish section
		 * below (checkAlarms/execOutput/monitor/fwdlink) touches no Lua
		 * state, so no per-state lock is needed here. */
		pvt->luaCompleted = 0;
	}
	else
	{
		/* ---- PASS 1: Load inputs, execute Lua ---- */

		/* Set pact FIRST: while pact is TRUE, dbProcess() will not
		 * re-enter process(), which guarantees a RELO state swap below
		 * cannot race an in-flight async callback for this record. */
		record->pact = TRUE;
		recGblGetTimeStamp(record);

		/* Clear any existing error message */
		if (record->err[0] != '\0')
		{
			memset(record->err, 0, sizeof(record->err));
			db_post_events(record, &record->err, DBE_VALUE);
		}

		/* Reload state if configured. Called OUTSIDE the per-state lock:
		 * on the swap path initState() may luaStateUnref()/recreate
		 * record->state, which would free the very mutex a guard is
		 * holding. The pact interlock (above) prevents a concurrent
		 * async callback for THIS record during the swap, and a private
		 * (unnamed) owned state has no other users. If the owned state
		 * has been shared via a name, initState() does not swap it at all
		 * (see reloadInPlace), so shared users are never stranded. */
		if (record->relo == luascriptRELO_Always)
		{
			memset(record->pcode, 0, CODE_SIZE);

			long status = initState(record);

			if (status) { record->pact = FALSE; return status; }

			compilePcal(record);
		}

		/* Lock the (possibly newly-created) current state for the
		 * input-load, PCAL evaluation, and (sync) execution. Every
		 * return path below auto-releases via RAII. */
		{
			LuaStateGuard guard((lua_State*) record->state);

			/* Shared across both input loops so a description-field alias
			 * name claimed by a numeric input is also rejected if a string
			 * input repeats it (first-claim-wins). */
			AliasClaims claims;
			claims.count = 0;

			long status = loadNumbers(record, &claims);

			if (status)    { record->pact = FALSE; return status; }

			status = loadStrings(record, &claims);

			if (status)    { record->pact = FALSE; return status; }

			/* Check process condition (POPT/PCAL) */
			if (record->popt == luascriptPOPT_Conditional)
			{
				lua_State* state = (lua_State*) record->state;

				if (record->pcal[0] == '\0')
				{
					/* Empty PCAL -- don't process */
					record->pact = FALSE;
					return 0;
				}

				if (pvt->pcalRef == LUA_NOREF)
				{
					/* PCAL compilation failed -- report error, don't process */
					strncpy(record->err, "PCAL failed to compile", sizeof(record->err) - 1);
					record->err[sizeof(record->err) - 1] = '\0';
					db_post_events(record, &record->err, DBE_VALUE);
					record->pact = FALSE;
					return 0;
				}

				/* Push and call the compiled PCAL chunk */
				lua_rawgeti(state, LUA_REGISTRYINDEX, pvt->pcalRef);
				int pcal_status = lua_pcall(state, 0, 1, 0);

				if (pcal_status != LUA_OK)
				{
					/* PCAL runtime error -- log to ERR, skip CODE */
					const char* msg = lua_tostring(state, -1);
					std::string err(msg ? msg : "PCAL error");
					strncpy(record->err, err.c_str(), sizeof(record->err) - 1);
					record->err[sizeof(record->err) - 1] = '\0';
					db_post_events(record, &record->err, DBE_VALUE);
					lua_pop(state, 1);
					record->pact = FALSE;
					return 0;
				}

				int should_process = lua_toboolean(state, -1);
				lua_pop(state, 1);

				if (!should_process)
				{
					record->pact = FALSE;
					return 0;
				}
			}

			/* Clear the reload flag now that inputs are loaded */
			pvt->stateReloaded = 0;

			if (record->sync == luascriptSYNC_Asynchronous)
			{
				/* Queue Lua execution to the callback thread. The guard
				 * releases the lock here; the callback re-acquires it. */
				callbackSetPriority(record->prio, &pvt->luaExecCb);
				callbackRequest(&pvt->luaExecCb);
				return 0;
			}

			/* Synchronous: execute Lua inline (still under the lock) */
			executeLua(record);
			handleResults(record);
		}
	}

	/* ---- PASS 2 (async) or continuation (sync): finish processing ---- */

	recGblGetTimeStamp(record);
	checkAlarms(record);
	execOutput(record);

	/* Don't process forward link if IVOA says don't drive */
	if (pvt->luaError && record->ivoa == menuIvoaDon_t_drive_outputs)
	{
		monitor(record);
		record->pact = FALSE;
		return 0;
	}

	monitor(record);
	recGblFwdLink(record);
	record->pact = FALSE;

	return 0;
}

static long special(dbAddr* paddr, int after)
{
	if (!after)    { return 0; }

	luascriptRecord* record = (luascriptRecord*) paddr->precord;
	rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

	int field_index = dbGetFieldIndex(paddr);

	if (field_index == luascriptRecordCODE)
	{
		/* initState may swap record->state; compilePcal needs the
		 * current state locked. initState is safe unlocked (special
		 * runs under dbScanLock and pact prevents concurrent process). */
		initState(record);
		LuaStateGuard guard((lua_State*) record->state);
		compilePcal(record);
	}
	else if (field_index == luascriptRecordPCAL)
	{
		LuaStateGuard guard((lua_State*) record->state);
		compilePcal(record);
	}
	else if (field_index == luascriptRecordFRLD && record->frld)
	{
		memset(record->pcode, 0, CODE_SIZE);
		initState(record);
		LuaStateGuard guard((lua_State*) record->state);
		compilePcal(record);
		record->frld = 0;
	}
	else if (isLink(field_index))
	{
		int offset = field_index - luascriptRecordINPA;

		DBLINK* field = &record->inpa + offset;
		double* value = &record->a + offset;
		unsigned short* valid = &record->inav + offset;
		char* name = field->value.pv_link.pvname;

		dbAddr address;
		dbAddr* paddress = &address;

		rpvtStruct* pvt = (rpvtStruct*) record->rpvt;

		if (field_index == luascriptRecordOUT)    { pvt->outlink_field_type = DBF_NOACCESS; }

		if (field->type == CONSTANT)
		{
			if (field_index <= luascriptRecordINPJ)
			{
				recGblInitConstantLink(field, DBF_DOUBLE, value);
				db_post_events(record, value, DBE_VALUE);
			}

			*valid = luascriptINAV_CON;
		}
		else if (!dbNameToAddr(name, paddress))
		{
			short pvlMask = field->value.pv_link.pvlMask;
			short isCA = pvlMask & (pvlOptCA | pvlOptCP | pvlOptCPP);

			if (field_index <= luascriptRecordINPJ || field_index > luascriptRecordINJJ || !isCA)
			{
				*valid = luascriptINAV_LOC;
			}
			else
			{
				*valid = luascriptINAV_EXT_NC;

				if (!pvt->wd_id_1_LOCK)
				{
					callbackRequestDelayed(&pvt->checkLinkCb, .5);
					pvt->wd_id_1_LOCK = 1;
					pvt->caLinkStat = CA_LINKS_NOT_OK;
				}
			}

			if (field_index == luascriptRecordOUT)
			{
				pvt->outlink_field_type = paddress->field_type;

				if (paddress->field_type >= DBF_INLINK && paddress->field_type <= DBF_FWDLINK)
				{
					if (! (pvlMask & pvlOptCA))
					{
						errlogPrintf("luascriptRecord(%s):non-CA link to link field\n", name);
					}
				}

				if (record->wait && !(pvlMask & pvlOptCA))
				{
					errlogPrintf("luascriptRecord(%s):Can't wait with non-CA link attribute\n", name);
				}
			}
		}
		else
		{
			*valid = luascriptINAV_EXT_NC;

			if (!pvt->wd_id_1_LOCK)
			{
				callbackRequestDelayed(&pvt->checkLinkCb,.5);
				pvt->wd_id_1_LOCK = 1;
				pvt->caLinkStat = CA_LINKS_NOT_OK;
			}
		}

		db_post_events(record, valid, DBE_VALUE);
	}

	return 0;
}

static long get_precision(const dbAddr* paddr, long* precision)
{
	luascriptRecord *record = (luascriptRecord *) paddr->precord;
	int index = dbGetFieldIndex(paddr);

	*precision = record->prec;

	if (index == luascriptRecordVAL) return 0;

	recGblGetPrec(paddr, precision);
	return 0;
}

static long get_units(dbAddr* paddr, char* units)
{
	luascriptRecord *record = (luascriptRecord *) paddr->precord;

	strncpy(units, record->egu, DB_UNITS_SIZE);
	return 0;
}

static long get_graphic_double(dbAddr* paddr, struct dbr_grDouble* pgd)
{
	luascriptRecord *record = (luascriptRecord *) paddr->precord;
	int index = dbGetFieldIndex(paddr);

	if (index == luascriptRecordVAL)
	{
		pgd->upper_disp_limit = record->hopr;
		pgd->lower_disp_limit = record->lopr;
	}
	else
	{
		recGblGetGraphicDouble(paddr, pgd);
	}

	return 0;
}

static long get_control_double(dbAddr* paddr, struct dbr_ctrlDouble* pcd)
{
	luascriptRecord *record = (luascriptRecord *) paddr->precord;
	int index = dbGetFieldIndex(paddr);

	if (index == luascriptRecordVAL)
	{
		pcd->upper_ctrl_limit = record->hopr;
		pcd->lower_ctrl_limit = record->lopr;
	}
	else
	{
		recGblGetControlDouble(paddr, pcd);
	}

	return 0;
}

static long get_alarm_double(dbAddr* paddr, struct dbr_alDouble* pad)
{
	luascriptRecord *record = (luascriptRecord *) paddr->precord;
	int index = dbGetFieldIndex(paddr);

	if (index == luascriptRecordVAL)
	{
		pad->upper_alarm_limit = record->hihi;
		pad->upper_warning_limit = record->high;
		pad->lower_warning_limit = record->low;
		pad->lower_alarm_limit = record->lolo;
	}
	else
	{
		recGblGetAlarmDouble(paddr, pad);
	}

	return 0;
}

static void checkAlarms(luascriptRecord* record)
{
	double val, hyst, lalm;
	double hihi, high, low, lolo;
	unsigned short hhsv, hsv, lsv, llsv;

	if (record->udf)
	{
		recGblSetSevr(record, UDF_ALARM, record->udfs);
		return;
	}

	hihi = record->hihi;
	high = record->high;
	low  = record->low;
	lolo = record->lolo;
	hhsv = record->hhsv;
	hsv  = record->hsv;
	lsv  = record->lsv;
	llsv = record->llsv;
	val  = record->val;
	hyst = record->hyst;
	lalm = record->lalm;

	if (hhsv && (val >= hihi || ((lalm == hihi) && (val >= hihi - hyst))))
	{
		if (recGblSetSevr(record, HIHI_ALARM, hhsv))
			record->lalm = hihi;
		return;
	}

	if (llsv && (val <= lolo || ((lalm == lolo) && (val <= lolo + hyst))))
	{
		if (recGblSetSevr(record, LOLO_ALARM, llsv))
			record->lalm = lolo;
		return;
	}

	if (hsv && (val >= high || ((lalm == high) && (val >= high - hyst))))
	{
		if (recGblSetSevr(record, HIGH_ALARM, hsv))
			record->lalm = high;
		return;
	}

	if (lsv && (val <= low || ((lalm == low) && (val <= low + hyst))))
	{
		if (recGblSetSevr(record, LOW_ALARM, lsv))
			record->lalm = low;
		return;
	}

	record->lalm = val;
}

static void monitor(luascriptRecord* record)
{
	unsigned monitor_mask = recGblResetAlarms(record);

	/* VAL deadband checks */
	double delta = record->mlst - record->val;
	if (delta < 0.0) delta = -delta;
	if (!(delta <= record->mdel))  /* handles NaN */
		monitor_mask |= DBE_VALUE;

	delta = record->alst - record->val;
	if (delta < 0.0) delta = -delta;
	if (!(delta <= record->adel))
		monitor_mask |= DBE_LOG;

	if (monitor_mask)
		db_post_events(record, &record->val, monitor_mask);

	if (monitor_mask & DBE_VALUE) record->mlst = record->val;
	if (monitor_mask & DBE_LOG)   record->alst = record->val;

	/* SVAL changes */
	if (strcmp(record->sval, record->psvl))
		db_post_events(record, &record->sval, DBE_VALUE | DBE_LOG);

	/* AVAL changes */
	if (record->aval && record->pavl &&
	    (record->asiz != record->pasz || memcmp(record->aval, record->pavl, record->asiz)))
		db_post_events(record, &record->aval, DBE_VALUE | DBE_LOG);
	else if (record->aval && !record->pavl)
		db_post_events(record, &record->aval, DBE_VALUE | DBE_LOG);

	/* Input monitors (A-J) */
	double* new_val = &record->a;
	double* old_val = &record->pa;

	for (unsigned index = 0; index < NUM_ARGS; index += 1)
	{
		if (*new_val != *old_val)
		{
			db_post_events(record, new_val, DBE_VALUE | DBE_LOG);
			*old_val = *new_val;
		}

		new_val++;
		old_val++;
	}

	/* Input monitors (AA-JJ) */
	char*  new_str = (char*)  &record->aa;
	char** old_str = (char**) &record->paa;

	for (unsigned index = 0; index < STR_ARGS; index += 1)
	{
		if (strcmp(new_str, *old_str))
		{
			db_post_events(record, new_str, DBE_VALUE | DBE_LOG);
			memcpy(*old_str, new_str, STRING_SIZE);
		}

		old_str++;
		new_str += STRING_SIZE;
	}
}
