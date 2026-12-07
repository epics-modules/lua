#include "devUtil.h"
#include "luaEpics.h"

#include "lua.h"

#include <longinRecord.h>
#include <dbCommon.h>
#include <devSup.h>
#include <recGbl.h>
#include <alarm.h>
#include <epicsExport.h>

static void pushRecord(struct longinRecord* record)
{
	Protocol* proto = (Protocol*) record->dpvt;
	lua_State* state = proto->state;
	
	luaGeneratePV(state, record->name);
}

static long readData(struct longinRecord* record)
{
	int type;
	Protocol* proto = (Protocol*) record->dpvt;
	
	if (!proto)
	{
		recGblSetSevr((dbCommon*) record, READ_ALARM, INVALID_ALARM);
		return -1;
	}
	
	LuaStateGuard guard(proto->state);

	lua_getglobal(proto->state, proto->function_name);
	pushRecord(record);
	
	if (runFunction(proto, (dbCommon*) record, READ_ALARM))    { return -1; }
	
	type = lua_type(proto->state, -1);
	
	switch (type)
	{		
		case LUA_TNUMBER:
		{
			if (! lua_isinteger(proto->state, -1))
			{ 
				lua_pop(proto->state, 1);
				recGblSetSevr((dbCommon*) record, READ_ALARM, INVALID_ALARM);
				return -1;
			}
			else
			{
				long val = lua_tointeger(proto->state, -1);
				record->val = val;
				record->udf = FALSE;
			
				lua_pop(proto->state, 1);
				return 0;
			}
		}
		
		case LUA_TNIL:
			lua_pop(proto->state, 1);
			return 0;
		
		default:
			lua_pop(proto->state, 1);
			recGblSetSevr((dbCommon*) record, READ_ALARM, INVALID_ALARM);
			return -1;
	}
	
	return 0;
}


static long initRecord (dbCommon* record)
{
	longinRecord* longin = (longinRecord*) record;
	
	longin->dpvt = parseINPOUT(&longin->inp);
	
	if (!longin->dpvt)
	{
		recGblSetSevr(record, LINK_ALARM, INVALID_ALARM);
		return -1;
	}
	
	return 0;
}

extern "C"
{

#ifndef HAS_longindset
typedef struct longindset {
    dset common;
    long (*read_longin)(struct longinRecord *prec);
} longindset;
#  define LUA_DEV_INIT(fn) ((DEVSUPFUN)(fn))
#else
#  define LUA_DEV_INIT(fn) (fn)
#endif
longindset devLuaLongin = {
    { 5, NULL, NULL, LUA_DEV_INIT(initRecord), NULL },
    readData
};

#undef LUA_DEV_INIT
epicsExportAddress(dset, devLuaLongin);

}
