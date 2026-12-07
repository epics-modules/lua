#include "devUtil.h"
#include "luaEpics.h"

#include "lua.h"

#include <aoRecord.h>
#include <dbCommon.h>
#include <devSup.h>
#include <recGbl.h>
#include <alarm.h>
#include <epicsExport.h>


static void pushRecord(struct aoRecord* record)
{
	Protocol* proto = (Protocol*) record->dpvt;
	lua_State* state = proto->state;
	
	luaGeneratePV(state, record->name);
}

static long writeData(struct aoRecord* record)
{
	int type;
	Protocol* proto = (Protocol*) record->dpvt;

	if (!proto)
	{
		recGblSetSevr((dbCommon*) record, WRITE_ALARM, INVALID_ALARM);
		return -1;
	}

	LuaStateGuard guard(proto->state);

	lua_getglobal(proto->state, proto->function_name);
	pushRecord(record);
	
	if (runFunction(proto, (dbCommon*) record, WRITE_ALARM))    { return -1; }
	
	type = lua_type(proto->state, -1);
	
	switch (type)
	{
		case LUA_TNIL:
			lua_pop(proto->state, 1);
			return 0;
			
		default:
			lua_pop(proto->state, 1);
			recGblSetSevr((dbCommon*) record, WRITE_ALARM, INVALID_ALARM);
			return -1;
	}
	
	return 0;
}


static long initRecord (dbCommon* record)
{
	aoRecord* ao = (aoRecord*) record;
	
	ao->dpvt = parseINPOUT(&ao->out);
	
	if (!ao->dpvt)
	{
		recGblSetSevr(record, LINK_ALARM, INVALID_ALARM);
		return -1;
	}
	
	return 0;
}

extern "C"
{

#ifndef HAS_aodset
typedef struct aodset {
    dset common;
    long (*write_ao)(struct aoRecord *prec);
    long (*special_linconv)(struct aoRecord *prec, int after);
} aodset;
#  define LUA_DEV_INIT(fn) ((DEVSUPFUN)(fn))
#else
#  define LUA_DEV_INIT(fn) (fn)
#endif
aodset devLuaAo = {
    { 6, NULL, NULL, LUA_DEV_INIT(initRecord), NULL },
    writeData,
    NULL
};

#undef LUA_DEV_INIT
epicsExportAddress(dset, devLuaAo);

}
