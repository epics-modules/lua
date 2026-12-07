#include "devUtil.h"
#include "luaEpics.h"

#include "lua.h"

#include <waveformRecord.h>
#include <dbCommon.h>
#include <devSup.h>
#include <recGbl.h>
#include <alarm.h>
#include <epicsExport.h>

static void pushRecord(struct waveformRecord* record)
{
	Protocol* proto = (Protocol*) record->dpvt;
	lua_State* state = proto->state;
	
	luaGeneratePV(state, record->name);
}

static long readData(struct waveformRecord* record)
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
		case LUA_TTABLE:
		{
			long count = luaTableToBuffer(proto->state, -1, record->ftvl,
			                              record->bptr, record->nelm);
			lua_pop(proto->state, 1);
			
			if (count < 0)
			{
				recGblSetSevr((dbCommon*) record, READ_ALARM, INVALID_ALARM);
				return -1;
			}
			
			record->nord = (epicsUInt32) count;
			record->udf = FALSE;
			return 0;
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
	waveformRecord* wf = (waveformRecord*) record;
	
	wf->dpvt = parseINPOUT(&wf->inp);
	
	if (!wf->dpvt)
	{
		recGblSetSevr(record, LINK_ALARM, INVALID_ALARM);
		return -1;
	}
	
	return 0;
}

extern "C"
{

#ifndef HAS_wfdset
typedef struct wfdset {
    dset common;
    long (*read_wf)(struct waveformRecord *prec);
} wfdset;
#  define LUA_DEV_INIT(fn) ((DEVSUPFUN)(fn))
#else
#  define LUA_DEV_INIT(fn) (fn)
#endif
wfdset devLuaWaveform = {
    { 5, NULL, NULL, LUA_DEV_INIT(initRecord), NULL },
    readData
};

#undef LUA_DEV_INIT
epicsExportAddress(dset, devLuaWaveform);

}
