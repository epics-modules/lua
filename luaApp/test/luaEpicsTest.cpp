/*
 * Tests for the epics library (epics.get, epics.put, epics.pv)
 *
 * Exercises the local PV fast path (dbGetField/dbPutField),
 * PV object creation and field access, return conventions,
 * and the info() function.
 */

#include <string.h>

#include <dbUnitTest.h>
#include <epicsUnitTest.h>
#include <testMain.h>

#include <dbAccess.h>
#include <errlog.h>
#include <epicsThread.h>
#include <epicsEvent.h>
#include <epicsAtomic.h>

#include "luaEpics.h"

/*
 * Declared here rather than including <cadef.h>. That header pulls in
 * db_access.h, which redefines the DBF and DBR field-type macros to
 * different numeric values than dbFldTypes.h, which would break
 * testdbGetFieldEqual() elsewhere in this file. We only compare context
 * pointers for equality, so an opaque handle is sufficient.
 */
extern "C" struct ca_client_context* ca_current_context(void);

extern "C" {
    void luaTest_registerRecordDeviceDriver(struct dbBase *);
}


/* Helper: run a Lua string and check if it succeeded */
static int doLua(lua_State* L, const char* code)
{
	return luaL_dostring(L, code);
}


/*
 * info() writes to stdout and returns nothing, so asserting its return
 * status only proves it did not crash. Capture stdout for the duration of
 * one call so the tests can verify the actual listing content.
 *
 * The original stdout file descriptor is saved with dup() and restored
 * with dup2() -- NOT freopen to a device name -- so that wherever the test
 * harness originally pointed stdout (a pipe/file for TAP capture under
 * runtests, or a terminal) is preserved exactly after the capture.
 *
 * Runs `code` in L and copies whatever info() printed into out/outsize
 * (NUL-terminated, possibly truncated). Returns the luaL_dostring status.
 */
#ifdef _WIN32
#  include <io.h>
#  define DUP    _dup
#  define DUP2   _dup2
#  define CLOSE  _close
#  define FILENO _fileno
#else
#  include <unistd.h>
#  define DUP    dup
#  define DUP2   dup2
#  define CLOSE  close
#  define FILENO fileno
#endif

static int runCapturingStdout(lua_State* L, const char* code,
                              char* out, size_t outsize)
{
	const char* capfile = "luaInfoCapture.out";

	out[0] = '\0';

	fflush(stdout);

	int saved_fd = DUP(FILENO(stdout));
	FILE* cap = fopen(capfile, "w+");
	if (saved_fd < 0 || cap == NULL)
	{
		if (cap)           { fclose(cap); }
		if (saved_fd >= 0) { CLOSE(saved_fd); }
		return -1;
	}

	DUP2(FILENO(cap), FILENO(stdout));

	int status = luaL_dostring(L, code);

	fflush(stdout);

	/* Restore the original stdout destination exactly. */
	DUP2(saved_fd, FILENO(stdout));
	CLOSE(saved_fd);
	fclose(cap);

	FILE* f = fopen(capfile, "r");
	if (f)
	{
		size_t n = fread(out, 1, outsize - 1, f);
		out[n] = '\0';
		fclose(f);
	}

	remove(capfile);
	return status;
}


/* ---- Local PV fast path tests ---- */

static void testGetLocalDouble(void)
{
	testDiag("===== epics library: get local double =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "result = epics.get('etest:test_ai')");
	
	lua_getglobal(L, "result");
	testOk(lua_isnumber(L, -1), "epics.get returns a number");
	testOk(lua_tonumber(L, -1) == 42.5, "Value is 42.5, got %g", lua_tonumber(L, -1));
	lua_pop(L, 1);
	
	lua_close(L);
}

static void testGetLocalString(void)
{
	testDiag("===== epics library: get local string =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "result = epics.get('etest:test_si')");
	
	lua_getglobal(L, "result");
	testOk(lua_isstring(L, -1), "epics.get returns a string");
	testOk(strcmp(lua_tostring(L, -1), "hello") == 0, 
	       "Value is 'hello', got '%s'", lua_tostring(L, -1));
	lua_pop(L, 1);
	
	lua_close(L);
}

static void testGetLocalInteger(void)
{
	testDiag("===== epics library: get local integer =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "result = epics.get('etest:test_li')");
	
	lua_getglobal(L, "result");
	testOk(lua_isinteger(L, -1), "epics.get returns an integer");
	testOk(lua_tointeger(L, -1) == 100, "Value is 100, got %lld", 
	       (long long) lua_tointeger(L, -1));
	lua_pop(L, 1);
	
	lua_close(L);
}

static void testPutLocalDouble(void)
{
	testDiag("===== epics library: put local double =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	int status = doLua(L, "epics.put('etest:test_ao', 99.9)");
	testOk(status == 0, "epics.put succeeds");
	
	testdbGetFieldEqual("etest:test_ao.VAL", DBF_DOUBLE, 99.9);
	
	lua_close(L);
}

static void testPutLocalString(void)
{
	testDiag("===== epics library: put local string =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	int status = doLua(L, "epics.put('etest:test_so', 'goodbye')");
	testOk(status == 0, "epics.put succeeds");
	
	testdbGetFieldEqual("etest:test_so.VAL", DBF_STRING, "goodbye");
	
	lua_close(L);
}

static void testLongStringRoundTrip(void)
{
	testDiag("===== epics library: long string (lso) round trip > 40 chars =====");

	lua_State* L = luaCreateState();

	doLua(L, "epics = require('epics')");
	/* 100-char string: longer than the 40-char DBF_STRING limit. The put
	 * must store the full value through the char-array view. */
	doLua(L, "longstr = string.rep('abcdefghij', 10)");
	int status = doLua(L, "epics.put('etest:test_lso', longstr)");
	testOk(status == 0, "epics.put of 100-char string succeeds");
	testdbGetFieldEqual("etest:test_lso.LEN", DBF_ULONG, 101);

	doLua(L, "result = epics.get('etest:test_lso')");
	lua_getglobal(L, "result");
	testOk(lua_isstring(L, -1), "epics.get on lso returns a string");
	if (lua_isstring(L, -1))
	{
		size_t len = 0;
		const char* s = lua_tolstring(L, -1, &len);
		testOk(len == 100, "returned string is 100 chars (not truncated), got %d",
		       (int) len);
		testOk(s != NULL && strncmp(s, "abcdefghij", 10) == 0,
		       "returned string content matches");
	}
	lua_pop(L, 1);

	lua_close(L);
}

static void testGetLocalWaveform(void)
{
	testDiag("===== epics library: get local waveform =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "result = epics.get('etest:test_dwf')");
	
	lua_getglobal(L, "result");
	testOk(lua_istable(L, -1), "epics.get on waveform returns a table");
	
	if (lua_istable(L, -1))
	{
		lua_geti(L, -1, 1);
		testOk(lua_tonumber(L, -1) == 1.0, "First element is 1.0, got %g", lua_tonumber(L, -1));
		lua_pop(L, 1);
		
		int len = (int) luaL_len(L, -1);
		testOk(len == 5, "Table has 5 elements, got %d", len);
	}
	lua_pop(L, 1);
	
	lua_close(L);
}


/* ---- PV object tests ---- */

static void testPvCreate(void)
{
	testDiag("===== epics library: pv creation =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "pv = epics.pv('etest:test_ai')");
	
	lua_getglobal(L, "pv");
	testOk(lua_isuserdata(L, -1), "epics.pv returns userdata");
	lua_pop(L, 1);
	
	lua_close(L);
}

static void testPvName(void)
{
	testDiag("===== epics library: pv.name =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "pv = epics.pv('etest:test_ai')");
	doLua(L, "result = pv.name");
	
	lua_getglobal(L, "result");
	testOk(lua_isstring(L, -1), "pv.name is a string");
	testOk(strcmp(lua_tostring(L, -1), "etest:test_ai") == 0,
	       "pv.name is 'etest:test_ai', got '%s'", lua_tostring(L, -1));
	lua_pop(L, 1);
	
	lua_close(L);
}

static void testPvReadField(void)
{
	testDiag("===== epics library: pv field read =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "pv = epics.pv('etest:test_ai')");
	doLua(L, "result = pv.VAL");
	
	lua_getglobal(L, "result");
	testOk(lua_isnumber(L, -1), "pv.VAL is a number");
	testOk(lua_tonumber(L, -1) == 42.5, "pv.VAL is 42.5, got %g", lua_tonumber(L, -1));
	lua_pop(L, 1);
	
	lua_close(L);
}

static void testPvWriteField(void)
{
	testDiag("===== epics library: pv field write =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "pv = epics.pv('etest:test_ao')");
	doLua(L, "pv.VAL = 77.7");
	
	testdbGetFieldEqual("etest:test_ao.VAL", DBF_DOUBLE, 77.7);
	
	lua_close(L);
}

static void testPvTostring(void)
{
	testDiag("===== epics library: pv tostring =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "pv = epics.pv('etest:test_ai')");
	doLua(L, "result = tostring(pv)");
	
	lua_getglobal(L, "result");
	testOk(strcmp(lua_tostring(L, -1), "etest:test_ai") == 0,
	       "tostring(pv) is 'etest:test_ai', got '%s'", lua_tostring(L, -1));
	lua_pop(L, 1);
	
	lua_close(L);
}


/* ---- Return convention tests ---- */

static void testPutReturnsNothing(void)
{
	testDiag("===== epics library: put returns nothing on success =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "result = epics.put('etest:test_ao', 1.0)");
	
	lua_getglobal(L, "result");
	testOk(lua_isnil(L, -1), "epics.put returns nothing (nil in global)");
	lua_pop(L, 1);
	
	lua_close(L);
}

static void testPutReturnsErrorString(void)
{
	testDiag("===== epics library: put returns error on failure =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "result = epics.put('nonexistent:pv', 1.0)");
	
	lua_getglobal(L, "result");
	testOk(lua_isstring(L, -1), "epics.put returns error string on failure");
	lua_pop(L, 1);
	
	lua_close(L);
}

static void testGetReturnsNilOnError(void)
{
	testDiag("===== epics library: get returns nil+error on failure =====");

	lua_State* L = luaCreateState();
	
	doLua(L, "epics = require('epics')");
	doLua(L, "val, err = epics.get('nonexistent:pv')");
	
	lua_getglobal(L, "val");
	testOk(lua_isnil(L, -1), "epics.get returns nil on failure");
	lua_pop(L, 1);
	
	lua_getglobal(L, "err");
	testOk(lua_isstring(L, -1), "epics.get returns error string as second value");
	lua_pop(L, 1);
	
	lua_close(L);
}


/* ---- info() function tests ---- */

static void testInfoNoArgs(void)
{
	testDiag("===== epics library: info() no args =====");

	lua_State* L = luaCreateState();

	char out[1024];
	int status = runCapturingStdout(L, "info()", out, sizeof(out));
	testOk(status == 0, "info() with no args returns cleanly");

	/* With no arguments info() prints a usage summary naming both forms. */
	testOk(strstr(out, "Usage:") != NULL &&
	       strstr(out, "info(library)") != NULL &&
	       strstr(out, "info(object)") != NULL,
	       "info() printed the usage summary, got: %s", out);

	lua_close(L);
}

static void testInfoNil(void)
{
	testDiag("===== epics library: info(nil) =====");

	lua_State* L = luaCreateState();

	char out[256];
	int status = runCapturingStdout(L, "info(nil)", out, sizeof(out));
	testOk(status == 0, "info(nil) returns cleanly");

	testOk(strstr(out, "Input is nil") != NULL,
	       "info(nil) reported the nil input, got: %s", out);

	lua_close(L);
}

static void testInfoLibrary(void)
{
	testDiag("===== epics library: info(epics) =====");

	lua_State* L = luaCreateState();

	doLua(L, "epics = require('epics')");

	char out[1024];
	int status = runCapturingStdout(L, "info(epics)", out, sizeof(out));
	testOk(status == 0, "info(epics) returns cleanly");

	/* info() must list the library's documented entries from epics._doc,
	 * not just avoid crashing. These strings come from the _doc table in
	 * luaopen_epics. */
	testOk(strstr(out, ".get(PV")  != NULL &&
	       strstr(out, ".put(PV")  != NULL &&
	       strstr(out, ".pv(PV")   != NULL,
	       "info(epics) listed the documented functions, got: %s", out);

	/* Verify _doc table exists */
	doLua(L, "result = epics._doc ~= nil");
	lua_getglobal(L, "result");
	testOk(lua_toboolean(L, -1), "epics._doc table exists");
	lua_pop(L, 1);

	lua_close(L);
}

static void testInfoPvObject(void)
{
	testDiag("===== epics library: info(pv_object) =====");

	lua_State* L = luaCreateState();

	doLua(L, "epics = require('epics')");
	doLua(L, "pv = epics.pv('etest:test_ai')");

	char out[1024];
	int status = runCapturingStdout(L, "info(pv)", out, sizeof(out));
	testOk(status == 0, "info(pv) returns cleanly");

	/* info() on a PV object must list its methods/properties from the
	 * metatable's _doc, proving the userdata metatable path works. */
	testOk(strstr(out, ".name") != NULL &&
	       strstr(out, ":get(") != NULL &&
	       strstr(out, ":put(") != NULL,
	       "info(pv) listed the PV methods/properties, got: %s", out);

	lua_close(L);
}


/* ---- CA context threading test (bug #9) ---- */

#define CA_CTX_THREADS 4

static struct ca_client_context* g_ctx_seen[CA_CTX_THREADS];
static epicsEventId g_ctx_done;
static int g_ctx_remaining;

static void caCtxWorker(void* arg)
{
    int id = (int)(long) arg;

    /* Each worker uses its own Lua state and makes a remote CA call
     * (nonexistent PV -> falls through to Channel Access, short
     * timeout). This exercises ensure_ca_context() on a fresh thread. */
    lua_State* L = luaCreateState();
    doLua(L, "epics = require('epics')");
    doLua(L, "epics.get('nonexistent:pv:zzz', 0.1)");

    /* Record the CA context this thread ended up attached to. */
    g_ctx_seen[id] = ca_current_context();

    lua_close(L);

    if (epicsAtomicDecrIntT(&g_ctx_remaining) == 0)
    {
        epicsEventSignal(g_ctx_done);
    }
}

static void testCaContextShared(void)
{
    testDiag("===== epics library: shared CA context across threads (bug #9) =====");

    g_ctx_done = epicsEventCreate(epicsEventEmpty);
    g_ctx_remaining = CA_CTX_THREADS;

    for (int i = 0; i < CA_CTX_THREADS; i++)
    {
        g_ctx_seen[i] = NULL;
        epicsThreadCreate("caCtxWorker",
                          epicsThreadPriorityMedium,
                          epicsThreadGetStackSize(epicsThreadStackMedium),
                          (EPICSTHREADFUNC) caCtxWorker,
                          (void*)(long) i);
    }

    int finished = (epicsEventWait(g_ctx_done) == epicsEventOK);
    testOk(finished, "all CA-context workers completed without crash");

    /* Every worker thread must have ended up attached to the SAME,
     * non-NULL shared context. The old per-state logic created a
     * separate context per thread. */
    testOk(g_ctx_seen[0] != NULL, "worker 0 has a CA context");

    int all_same = 1;
    for (int i = 1; i < CA_CTX_THREADS; i++)
    {
        if (g_ctx_seen[i] != g_ctx_seen[0])    { all_same = 0; break; }
    }
    testOk(all_same, "all worker threads share one CA context");

    epicsEventDestroy(g_ctx_done);
}

MAIN(luaEpicsTest)
{
	testPlan(0);

	testdbPrepare();

	testdbReadDatabase("luaTest.dbd", NULL, NULL);
	luaTest_registerRecordDeviceDriver(pdbbase);

	testdbReadDatabase("luaEpicsTest.db", "..", "P=etest:");

	eltc(0);
	testIocInitOk();
	eltc(1);

	/* Initialize waveform test data (replaces JSON INP syntax for 3.15 compat) */
	{
		DBADDR addr;
		double dvals[] = {1.0, 2.0, 3.0, 4.0, 5.0};
		dbNameToAddr("etest:test_dwf", &addr);
		dbPutField(&addr, DBF_DOUBLE, dvals, 5);

		char cvals[] = {72, 101, 108, 108, 111};  /* "Hello" */
		dbNameToAddr("etest:test_cwf", &addr);
		dbPutField(&addr, DBF_CHAR, cvals, 5);
	}

	/* Local PV fast path */
	testGetLocalDouble();
	testGetLocalString();
	testGetLocalInteger();
	testPutLocalDouble();
	testPutLocalString();
	testLongStringRoundTrip();
	testGetLocalWaveform();

	/* PV object */
	testPvCreate();
	testPvName();
	testPvReadField();
	testPvWriteField();
	testPvTostring();

	/* Return conventions */
	testPutReturnsNothing();
	testPutReturnsErrorString();
	testGetReturnsNilOnError();

	/* info() function */
	testInfoNoArgs();
	testInfoNil();
	testInfoLibrary();
	testInfoPvObject();

	/* CA context threading */
	testCaContextShared();

	testIocShutdownOk();
	testdbCleanup();

	return testDone();
}
