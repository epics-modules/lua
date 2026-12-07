#include "devUtil.h"
#include "luaEpics.h"

#include <mbboRecord.h>
#include <dbCommon.h>
#include <devSup.h>
#include <recGbl.h>
#include <alarm.h>
#include <epicsExport.h>

static void pushRecord(struct mbboRecord* record)
{
	Protocol* proto = (Protocol*) record->dpvt;
	lua_State* state = proto->state;
	
	luaGeneratePV(state, record->name);
}

static long writeData(struct mbboRecord* record)
{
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

	lua_pop(proto->state, 1);
	return 0;
}


static long initRecord (dbCommon* record)
{
	mbboRecord* mbbo = (mbboRecord*) record;
	
	mbbo->dpvt = parseINPOUT(&mbbo->out);
	
	if (!mbbo->dpvt)
	{
		recGblSetSevr(record, LINK_ALARM, INVALID_ALARM);
		return -1;
	}
	
	return 0;
}

extern "C"
{

#ifndef HAS_mbbodset
typedef struct mbbodset {
    dset common;
    long (*write_mbbo)(struct mbboRecord *prec);
} mbbodset;
#  define LUA_DEV_INIT(fn) ((DEVSUPFUN)(fn))
#else
#  define LUA_DEV_INIT(fn) (fn)
#endif
mbbodset devLuaMbbo = {
    { 5, NULL, NULL, LUA_DEV_INIT(initRecord), NULL },
    writeData
};

#undef LUA_DEV_INIT
epicsExportAddress(dset, devLuaMbbo);

}
