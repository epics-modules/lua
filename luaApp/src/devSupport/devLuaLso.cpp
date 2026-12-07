#include "devUtil.h"
#include "luaEpics.h"

#include <lsoRecord.h>
#include <dbCommon.h>
#include <devSup.h>
#include <recGbl.h>
#include <alarm.h>
#include <epicsExport.h>

static void pushRecord(struct lsoRecord* record)
{
	Protocol* proto = (Protocol*) record->dpvt;
	lua_State* state = proto->state;
	
	luaGeneratePV(state, record->name);
}

static long writeData(struct lsoRecord* record)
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
	lsoRecord* lso = (lsoRecord*) record;
	
	lso->dpvt = parseINPOUT(&lso->out);
	
	if (!lso->dpvt)
	{
		recGblSetSevr(record, LINK_ALARM, INVALID_ALARM);
		return -1;
	}
	
	return 0;
}

extern "C"
{

/* lsoRecord.h provides the lsodset type on both base 3.15 and 7, so it is
 * never redefined here. The two differ in layout: base 3.16+/7 nests a
 * typed dset (HAS_lsodset defined) and takes a type-safe init_record; base
 * 3.15 is a flat DEVSUPFUN table. Pick the matching aggregate initializer. */
#ifdef HAS_lsodset
lsodset devLuaLso = {
    { 5, NULL, NULL, initRecord, NULL },
    writeData
};
#else
lsodset devLuaLso = {
    5, NULL, NULL, (DEVSUPFUN) initRecord, NULL,
    (DEVSUPFUN) writeData
};
#endif
epicsExportAddress(dset, devLuaLso);

}
