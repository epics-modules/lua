#include "devUtil.h"
#include "luaEpics.h"

#include "lua.h"

#include <mbbiRecord.h>
#include <dbCommon.h>
#include <devSup.h>
#include <recGbl.h>
#include <alarm.h>
#include <string.h>
#include <epicsExport.h>

static void pushRecord(struct mbbiRecord* record)
{
	Protocol* proto = (Protocol*) record->dpvt;
	lua_State* state = proto->state;
	
	luaGeneratePV(state, record->name);
}

static long readData(struct mbbiRecord* record)
{
	int type, index;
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
			int val;
			
			if (! lua_isinteger(proto->state, -1))
			{ 
				lua_pop(proto->state, 1);
				recGblSetSevr((dbCommon*) record, READ_ALARM, INVALID_ALARM);
				return -1;
			}
			
			val = lua_tointeger(proto->state, -1);
			
			if (record->sdef)
			{
				for (index = 0; index < 16; index += 1)
				{
					if ((&record->zrvl)[index])
					{
					if (record->mask)    { val &= record->mask; }
					record->rval = val;
					record->udf = FALSE;
					lua_pop(proto->state, 1);
					return 0;
					}
				}
			}
			
			record->val = (short) val;
			record->udf = FALSE;
			lua_pop(proto->state, 1);
			return 2;
		}
		
		case LUA_TSTRING:
		{
			const char* buffer = lua_tostring(proto->state, -1);
			for (index = 0; index < 16; index += 1)
			{
				if (strcmp((&record->zrst)[index], buffer) == 0)
				{
					record->val = (short) index;
					record->udf = FALSE;
					lua_pop(proto->state, 1);
					return 2;
				}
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
	mbbiRecord* mbbi = (mbbiRecord*) record;
	
	mbbi->dpvt = parseINPOUT(&mbbi->inp);
	
	if (!mbbi->dpvt)
	{
		recGblSetSevr(record, LINK_ALARM, INVALID_ALARM);
		return -1;
	}
	
	return 0;
}

extern "C"
{

#ifndef HAS_mbbidset
typedef struct mbbidset {
    dset common;
    long (*read_mbbi)(struct mbbiRecord *prec);
} mbbidset;
#  define LUA_DEV_INIT(fn) ((DEVSUPFUN)(fn))
#else
#  define LUA_DEV_INIT(fn) (fn)
#endif
mbbidset devLuaMbbi = {
    { 5, NULL, NULL, LUA_DEV_INIT(initRecord), NULL },
    readData
};

#undef LUA_DEV_INIT
epicsExportAddress(dset, devLuaMbbi);

}
