#include "devUtil.h"
#include "luaEpics.h"

#include "lua.h"

#include <biRecord.h>
#include <dbCommon.h>
#include <devSup.h>
#include <recGbl.h>
#include <alarm.h>
#include <string.h>
#include <epicsExport.h>

static void pushRecord(struct biRecord* record)
{
	Protocol* proto = (Protocol*) record->dpvt;
	lua_State* state = proto->state;
	
	luaGeneratePV(state, record->name);
}

static long readData(struct biRecord* record)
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
			    int val = lua_tointeger(proto->state, -1);
			
			    if (record->mask) val &= record->mask;
			
		    record->rval = val;
		    record->udf = FALSE;
		
		    lua_pop(proto->state, 1);
		    return 0;
			}
		}
		
		case LUA_TSTRING:
		{
			const char* buffer = lua_tostring(proto->state, -1);
			
			if (strcmp(record->znam, buffer) == 0)
			{
				record->val = 0;
				record->udf = FALSE;
				lua_pop(proto->state, 1);
				return 2;
			}
			
			if (strcmp(record->onam, buffer) == 0)
			{
				record->val = 1;
				record->udf = FALSE;
				lua_pop(proto->state, 1);
				return 2;
			}
			
			lua_pop(proto->state, 1);
			recGblSetSevr((dbCommon*) record, READ_ALARM, INVALID_ALARM);
			return -1;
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
	biRecord* bi = (biRecord*) record;
	
	bi->dpvt = parseINPOUT(&bi->inp);
	
	if (!bi->dpvt)
	{
		recGblSetSevr(record, LINK_ALARM, INVALID_ALARM);
		return -1;
	}
	
	return 0;
}

extern "C"
{

#ifndef HAS_bidset
typedef struct bidset {
    dset common;
    long (*read_bi)(struct biRecord *prec);
} bidset;
#  define LUA_DEV_INIT(fn) ((DEVSUPFUN)(fn))
#else
#  define LUA_DEV_INIT(fn) (fn)
#endif
bidset devLuaBi = {
    { 5, NULL, NULL, LUA_DEV_INIT(initRecord), NULL },
    readData
};

#undef LUA_DEV_INIT
epicsExportAddress(dset, devLuaBi);

}
