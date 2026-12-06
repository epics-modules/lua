/*
 * Tests for the luascriptRecord
 *
 * Exercises inline CODE expressions, file-based scripts,
 * string/table returns, error handling, input fields,
 * output options, and asynchronous processing.
 */

#include <string.h>

#include <dbUnitTest.h>
#include <epicsUnitTest.h>
#include <testMain.h>

#include <dbAccess.h>
#include <errlog.h>
#include <epicsThread.h>
#include <envDefs.h>
#include <alarm.h>

#include "luaEpics.h"
#include "devUtil.h"
#include "luascriptRecord.h"

extern "C" {
    void luaTest_registerRecordDeviceDriver(struct dbBase *);
}

static void testNumericReturn(void)
{
    testDiag("===== luascriptRecord: numeric return =====");

    testdbPutFieldOk("test:setA", DBF_DOUBLE, 3.0);
    testdbPutFieldOk("test:setB", DBF_DOUBLE, 4.0);
    testdbPutFieldOk("test:add.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:add.VAL", DBF_DOUBLE, 7.0);

    testdbPutFieldOk("test:setA", DBF_DOUBLE, 10.0);
    testdbPutFieldOk("test:setB", DBF_DOUBLE, -3.0);
    testdbPutFieldOk("test:add.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:add.VAL", DBF_DOUBLE, 7.0);
}

static void testBooleanReturn(void)
{
    testDiag("===== luascriptRecord: boolean return =====");

    testdbPutFieldOk("test:bool_true.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:bool_true.VAL", DBF_DOUBLE, 1.0);
    testdbGetFieldEqual("test:bool_true.UDF", DBF_SHORT, 0);

    testdbPutFieldOk("test:bool_false.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:bool_false.VAL", DBF_DOUBLE, 0.0);
}

static void testStringReturn(void)
{
    testDiag("===== luascriptRecord: string return =====");

    testdbPutFieldOk("test:str.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:str.SVAL", DBF_STRING, "hello");
}

static void testTableReturn(void)
{
    testDiag("===== luascriptRecord: table return =====");

    testdbPutFieldOk("test:tbl.PROC", DBF_LONG, 1);
    /* After processing, ASIZ should be non-zero (array was created) */
    testdbGetFieldEqual("test:tbl.ASIZ", DBF_LONG, (int)(3 * sizeof(int)));
}

static void testErrorHandling(void)
{
    testDiag("===== luascriptRecord: error handling =====");

    testdbPutFieldOk("test:err.PROC", DBF_LONG, 1);

    /* ERR field should be populated with an error message */
    DBADDR addr;
    if (dbNameToAddr("test:err.ERR", &addr) == 0)
    {
        char err_msg[200];
        long nElements = 1;
        dbGetField(&addr, DBR_STRING, err_msg, NULL, &nElements, NULL);
        testOk(strlen(err_msg) > 0, "ERR field is populated: '%s'", err_msg);
    }
    else
    {
        testFail("Could not find test:err.ERR");
    }
}

static void testErrorColonPreserved(void)
{
    testDiag("===== luascriptRecord: error message colon not truncated (bug #15) =====");

    testdbPutFieldOk("test:err_colon.PROC", DBF_LONG, 1);

    /* error('luaerr:detail', 0) has no chunk:line: prefix. The old
     * first-colon strip would truncate to 'detail'; the fix keeps the
     * full message. */
    DBADDR addr;
    if (dbNameToAddr("test:err_colon.ERR", &addr) == 0)
    {
        char err_msg[64];
        long n = 1;
        dbGetField(&addr, DBR_STRING, err_msg, NULL, &n, NULL);
        testOk(strcmp(err_msg, "luaerr:detail") == 0,
               "ERR is 'luaerr:detail', got '%s'", err_msg);
    }
    else
    {
        testFail("Could not find test:err_colon.ERR");
    }
}

static void testFileBasedScript(void)
{
    testDiag("===== luascriptRecord: file-based script =====");

    testdbPutFieldOk("test:setA", DBF_DOUBLE, 5.0);
    testdbPutFieldOk("test:setB", DBF_DOUBLE, 8.0);
    testdbPutFieldOk("test:file.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:file.VAL", DBF_DOUBLE, 13.0);
}

static void testStringInputs(void)
{
    testDiag("===== luascriptRecord: string inputs =====");

    testdbPutFieldOk("test:setAA", DBF_STRING, "world");
    testdbPutFieldOk("test:strinp.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:strinp.SVAL", DBF_STRING, "hello world");
}

static void testAsyncProcessing(void)
{
    testDiag("===== luascriptRecord: async processing =====");

    testdbPutFieldOk("test:setA", DBF_DOUBLE, 21.0);
    testdbPutFieldOk("test:async.PROC", DBF_LONG, 1);

    /* Wait for the async thread to complete */
    epicsThreadSleep(0.5);

    testdbGetFieldEqual("test:async.VAL", DBF_DOUBLE, 42.0);
}

static void testUdfClearing(void)
{
    testDiag("===== luascriptRecord: UDF clearing =====");

    /* UDF should be 1 (TRUE) before first successful process */
    testdbGetFieldEqual("test:udf.UDF", DBF_SHORT, 1);

    testdbPutFieldOk("test:udf.PROC", DBF_LONG, 1);

    /* After processing, UDF should be cleared */
    testdbGetFieldEqual("test:udf.UDF", DBF_SHORT, 0);
    testdbGetFieldEqual("test:udf.VAL", DBF_DOUBLE, 42.0);
}

static void testCalcAlarmOnError(void)
{
    testDiag("===== luascriptRecord: alarm on error =====");

    testdbPutFieldOk("test:err.PROC", DBF_LONG, 1);

    /* CALC_ALARM is set first (INVALID_ALARM severity). checkAlarms then
     * checks UDF (still TRUE since no value was produced), but UDF_ALARM
     * at INVALID_ALARM cannot override since recGblSetSevr only replaces
     * when new severity is strictly greater. STAT = CALC_ALARM. */
    testdbGetFieldEqual("test:err.SEVR", DBF_SHORT, (int) INVALID_ALARM);
    testdbGetFieldEqual("test:err.STAT", DBF_SHORT, (int) CALC_ALARM);

    /* ERR field should be populated */
    DBADDR addr;
    if (dbNameToAddr("test:err.ERR", &addr) == 0)
    {
        char err_msg[200];
        long nElements = 1;
        dbGetField(&addr, DBR_STRING, err_msg, NULL, &nElements, NULL);
        testOk(strlen(err_msg) > 0, "ERR field is populated: '%s'", err_msg);
    }
    else
    {
        testFail("Could not find test:err.ERR");
    }
}

static void testHihiAlarm(void)
{
    testDiag("===== luascriptRecord: HIHI alarm =====");

    testdbPutFieldOk("test:setA", DBF_DOUBLE, 95.0);
    testdbPutFieldOk("test:alarm_hihi.PROC", DBF_LONG, 1);

    testdbGetFieldEqual("test:alarm_hihi.SEVR", DBF_SHORT, (int) MAJOR_ALARM);
    testdbGetFieldEqual("test:alarm_hihi.STAT", DBF_SHORT, (int) HIHI_ALARM);
}

static void testHighAlarm(void)
{
    testDiag("===== luascriptRecord: HIGH alarm =====");

    testdbPutFieldOk("test:setA", DBF_DOUBLE, 55.0);
    testdbPutFieldOk("test:alarm_hihi.PROC", DBF_LONG, 1);

    testdbGetFieldEqual("test:alarm_hihi.SEVR", DBF_SHORT, (int) MINOR_ALARM);
    testdbGetFieldEqual("test:alarm_hihi.STAT", DBF_SHORT, (int) HIGH_ALARM);
}

static void testLowAlarm(void)
{
    testDiag("===== luascriptRecord: LOW alarm =====");

    testdbPutFieldOk("test:setA", DBF_DOUBLE, -55.0);
    testdbPutFieldOk("test:alarm_hihi.PROC", DBF_LONG, 1);

    testdbGetFieldEqual("test:alarm_hihi.SEVR", DBF_SHORT, (int) MINOR_ALARM);
    testdbGetFieldEqual("test:alarm_hihi.STAT", DBF_SHORT, (int) LOW_ALARM);
}

static void testLoloAlarm(void)
{
    testDiag("===== luascriptRecord: LOLO alarm =====");

    testdbPutFieldOk("test:setA", DBF_DOUBLE, -95.0);
    testdbPutFieldOk("test:alarm_hihi.PROC", DBF_LONG, 1);

    testdbGetFieldEqual("test:alarm_hihi.SEVR", DBF_SHORT, (int) MAJOR_ALARM);
    testdbGetFieldEqual("test:alarm_hihi.STAT", DBF_SHORT, (int) LOLO_ALARM);
}

static void testNoAlarm(void)
{
    testDiag("===== luascriptRecord: no alarm in range =====");

    testdbPutFieldOk("test:setA", DBF_DOUBLE, 25.0);
    testdbPutFieldOk("test:alarm_hihi.PROC", DBF_LONG, 1);

    testdbGetFieldEqual("test:alarm_hihi.SEVR", DBF_SHORT, (int) NO_ALARM);
}

/* --- Array I/O tests --- */

static void testDoubleArrayInput(void)
{
    testDiag("===== luascriptRecord: double array input =====");

    testdbPutFieldOk("test:arr_double.PROC", DBF_LONG, 1);
    /* arr_sum adds 1+2+3+4+5 = 15 */
    testdbGetFieldEqual("test:arr_double.VAL", DBF_DOUBLE, 15.0);
}

static void testIntArrayInput(void)
{
    testDiag("===== luascriptRecord: integer array input =====");

    testdbPutFieldOk("test:arr_int.PROC", DBF_LONG, 1);
    /* arr_count returns #AA = 5 */
    testdbGetFieldEqual("test:arr_int.VAL", DBF_DOUBLE, 5.0);
}

static void testCharArrayInput(void)
{
    testDiag("===== luascriptRecord: char array input (string) =====");

    testdbPutFieldOk("test:arr_char.PROC", DBF_LONG, 1);
    /* str_len returns #AA where AA is "Hello" (5 chars) */
    testdbGetFieldEqual("test:arr_char.VAL", DBF_DOUBLE, 5.0);
}

static void testStringArrayInput(void)
{
    testDiag("===== luascriptRecord: string array input =====");

    testdbPutFieldOk("test:arr_string.PROC", DBF_LONG, 1);
    /* str_first returns AA[1] = "alpha" */
    testdbGetFieldEqual("test:arr_string.SVAL", DBF_STRING, "alpha");
}

static void testShortArrayInput(void)
{
    testDiag("===== luascriptRecord: SHORT array input (bug #8) =====");

    /* arr_sum over {1..10} = 55. Without the fix, createTable<epicsInt16>
     * with DBR_LONG writes 4-byte ints into a 2-byte buffer -> overflow
     * and garbage sum. */
    testdbPutFieldOk("test:arr_short.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:arr_short.VAL", DBF_DOUBLE, 55.0);
}

static void testFloatArrayInput(void)
{
    testDiag("===== luascriptRecord: FLOAT array input (bug #8) =====");

    /* arr_sum over {1..10} = 55. Without the fix, createTable<epicsFloat32>
     * with DBR_DOUBLE writes 8-byte doubles into a 4-byte buffer. */
    testdbPutFieldOk("test:arr_float.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:arr_float.VAL", DBF_DOUBLE, 55.0);
}

static void testStringArrayOutput(void)
{
    testDiag("===== luascriptRecord: string-array output =====");

    testdbPutFieldOk("test:arr_str_output.PROC", DBF_LONG, 1);

    /* {'alpha','beta','gamma'} -> DBF_STRING array (ATYP=String=3),
     * ASIZ = 3 * MAX_STRING_SIZE. */
    testdbGetFieldEqual("test:arr_str_output.ATYP", DBF_SHORT, 3);   /* String */
    testdbGetFieldEqual("test:arr_str_output.ASIZ", DBF_LONG, (int)(3 * MAX_STRING_SIZE));

    /* The strings must round-trip to the output waveform. */
    DBADDR addr;
    if (dbNameToAddr("test:str_output_wf", &addr) == 0)
    {
        char vals[5][MAX_STRING_SIZE];
        memset(vals, 0, sizeof(vals));
        long n = 3;
        dbGetField(&addr, DBF_STRING, vals, NULL, &n, NULL);
        testOk(strcmp(vals[0], "alpha") == 0 &&
               strcmp(vals[1], "beta")  == 0 &&
               strcmp(vals[2], "gamma") == 0,
               "output is {'%s','%s','%s'}", vals[0], vals[1], vals[2]);
    }
    else
    {
        testFail("Could not find test:str_output_wf");
    }
}

static void testTablePromote(void)
{
    testDiag("===== luascriptRecord: table int/float promotion (bug #13) =====");

    testdbPutFieldOk("test:tbl_promote.PROC", DBF_LONG, 1);

    /* {1, 2.5, 3} must become a DOUBLE array (ATYP=Double=1), 3 elems. */
    testdbGetFieldEqual("test:tbl_promote.ATYP", DBF_SHORT, 1);   /* Double */
    testdbGetFieldEqual("test:tbl_promote.ASIZ", DBF_LONG, (int)(3 * sizeof(double)));

    /* The promoted values (esp. 2.5) must be preserved in the output. */
    DBADDR addr;
    if (dbNameToAddr("test:promote_wf", &addr) == 0)
    {
        double vals[10] = {0};
        long n = 3;
        dbGetField(&addr, DBF_DOUBLE, vals, NULL, &n, NULL);
        testOk(vals[0] == 1.0 && vals[1] == 2.5 && vals[2] == 3.0,
               "promoted values are {1, 2.5, 3}, got {%g, %g, %g}",
               vals[0], vals[1], vals[2]);
    }
    else
    {
        testFail("Could not find test:promote_wf");
    }
}

static void testTableInteger(void)
{
    testDiag("===== luascriptRecord: all-integer table stays integer (bug #13) =====");

    testdbPutFieldOk("test:tbl_int.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:tbl_int.ATYP", DBF_SHORT, 0);   /* Integer */
    testdbGetFieldEqual("test:tbl_int.ASIZ", DBF_LONG, (int)(3 * sizeof(int)));
}

static void testTableHole(void)
{
    testDiag("===== luascriptRecord: nil hole ends the array (bug #13) =====");

    testdbPutFieldOk("test:tbl_hole.PROC", DBF_LONG, 1);
    /* {1, nil, 3} -> stops at first nil -> 1 integer element, no crash. */
    testdbGetFieldEqual("test:tbl_hole.ATYP", DBF_SHORT, 0);   /* Integer */
    testdbGetFieldEqual("test:tbl_hole.ASIZ", DBF_LONG, (int)(1 * sizeof(int)));
}

static void testTableCoerce(void)
{
    testDiag("===== luascriptRecord: non-number coerced in numeric table (bug #13) =====");

    testdbPutFieldOk("test:tbl_coerce.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:tbl_coerce.ATYP", DBF_SHORT, 0);   /* Integer */
    testdbGetFieldEqual("test:tbl_coerce.ASIZ", DBF_LONG, (int)(3 * sizeof(int)));

    /* {1, 'x', 3} -> 'x' coerces to 0 -> {1, 0, 3}. */
    DBADDR addr;
    if (dbNameToAddr("test:coerce_wf", &addr) == 0)
    {
        epicsInt32 vals[10] = {0};
        long n = 3;
        dbGetField(&addr, DBF_LONG, vals, NULL, &n, NULL);
        testOk(vals[0] == 1 && vals[1] == 0 && vals[2] == 3,
               "coerced values are {1, 0, 3}, got {%d, %d, %d}",
               (int) vals[0], (int) vals[1], (int) vals[2]);
    }
    else
    {
        testFail("Could not find test:coerce_wf");
    }
}

static void testArrayOutput(void)
{
    testDiag("===== luascriptRecord: array output =====");

    testdbPutFieldOk("test:arr_output.PROC", DBF_LONG, 1);
    /* Returns {10,20,30} -- ASIZ should be non-zero */
    testdbGetFieldEqual("test:arr_output.ASIZ", DBF_LONG, (int)(3 * sizeof(double)));
}

/* --- Additional async tests --- */

static void testAsyncSameResult(void)
{
    testDiag("===== luascriptRecord: async same result as sync =====");

    testdbPutFieldOk("test:setA", DBF_DOUBLE, 7.0);
    testdbPutFieldOk("test:setB", DBF_DOUBLE, 3.0);
    testdbPutFieldOk("test:async_val.PROC", DBF_LONG, 1);

    epicsThreadSleep(0.5);

    testdbGetFieldEqual("test:async_val.VAL", DBF_DOUBLE, 10.0);
}

static void testAsyncPactClears(void)
{
    testDiag("===== luascriptRecord: async PACT clears =====");

    testdbPutFieldOk("test:async_val.PROC", DBF_LONG, 1);

    epicsThreadSleep(0.5);

    testdbGetFieldEqual("test:async_val.PACT", DBF_SHORT, 0);
}

static void testAsyncError(void)
{
    testDiag("===== luascriptRecord: async error sets alarm =====");

    testdbPutFieldOk("test:async_err.PROC", DBF_LONG, 1);

    epicsThreadSleep(0.5);

    testdbGetFieldEqual("test:async_err.SEVR", DBF_SHORT, (int) INVALID_ALARM);
    testdbGetFieldEqual("test:async_err.STAT", DBF_SHORT, (int) CALC_ALARM);
}

/* --- IVOA tests --- */

static void testIvoaContinue(void)
{
    testDiag("===== luascriptRecord: IVOA continue normally =====");

    testdbPutFieldOk("test:ivoa_continue.PROC", DBF_LONG, 1);
    /* Error occurred but IVOA=Continue -- alarm should be set */
    testdbGetFieldEqual("test:ivoa_continue.SEVR", DBF_SHORT, (int) INVALID_ALARM);
}

static void testIvoaDontDrive(void)
{
    testDiag("===== luascriptRecord: IVOA don't drive outputs =====");

    /* Set target to a known value */
    testdbPutFieldOk("test:ivoa_target", DBF_DOUBLE, 123.0);

    testdbPutFieldOk("test:ivoa_dont.PROC", DBF_LONG, 1);
    /* Target should NOT have changed */
    testdbGetFieldEqual("test:ivoa_target.VAL", DBF_DOUBLE, 123.0);
    /* Alarm should still be set */
    testdbGetFieldEqual("test:ivoa_dont.SEVR", DBF_SHORT, (int) INVALID_ALARM);
}

static void testIvoaSetToIvov(void)
{
    testDiag("===== luascriptRecord: IVOA set to IVOV =====");

    /* Set target to a known value */
    testdbPutFieldOk("test:ivoa_target", DBF_DOUBLE, 0.0);

    testdbPutFieldOk("test:ivoa_setivov.PROC", DBF_LONG, 1);
    /* VAL should be IVOV (99.0) */
    testdbGetFieldEqual("test:ivoa_setivov.VAL", DBF_DOUBLE, 99.0);
}

static void testIvoaNoEffectOnSuccess(void)
{
    testDiag("===== luascriptRecord: IVOA no effect on success =====");

    testdbPutFieldOk("test:ivoa_success.PROC", DBF_LONG, 1);
    /* Code returns 42, not IVOV (99) */
    testdbGetFieldEqual("test:ivoa_success.VAL", DBF_DOUBLE, 42.0);
}

/* --- OOPT tests --- */

static void testOoptNever(void)
{
    testDiag("===== luascriptRecord: OOPT never =====");

    /* Set target to known value */
    testdbPutFieldOk("test:oopt_target", DBF_DOUBLE, 0.0);

    testdbPutFieldOk("test:oopt_never.PROC", DBF_LONG, 1);
    /* VAL is 42 but OOPT=Never, so target should NOT change */
    testdbGetFieldEqual("test:oopt_never.VAL", DBF_DOUBLE, 42.0);
    testdbGetFieldEqual("test:oopt_target.VAL", DBF_DOUBLE, 0.0);
}


/* --- POPT/PCAL tests --- */

static void testPoptAlways(void)
{
    testDiag("===== luascriptRecord: POPT always =====");

    testdbPutFieldOk("test:setA", DBF_DOUBLE, 5.0);
    testdbPutFieldOk("test:popt_always.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:popt_always.VAL", DBF_DOUBLE, 6.0);

    /* Process again without changing A -- should still run CODE */
    testdbPutFieldOk("test:popt_always.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:popt_always.VAL", DBF_DOUBLE, 6.0);
}

static void testPoptConditional(void)
{
    testDiag("===== luascriptRecord: POPT conditional =====");

    /* Change A and process -- PCAL="_A" should be true, CODE runs */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 10.0);
    testdbPutFieldOk("test:popt_cond.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:popt_cond.VAL", DBF_DOUBLE, 11.0);

    /* Process again without changing A -- _A is false, CODE skipped */
    testdbPutFieldOk("test:popt_cond.PROC", DBF_LONG, 1);
    /* VAL should still be 11.0 from the previous process */
    testdbGetFieldEqual("test:popt_cond.VAL", DBF_DOUBLE, 11.0);

    /* Change A again -- CODE should run again */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 20.0);
    testdbPutFieldOk("test:popt_cond.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:popt_cond.VAL", DBF_DOUBLE, 21.0);
}

static void testPcalEmpty(void)
{
    testDiag("===== luascriptRecord: PCAL empty =====");

    /* POPT=Conditional but PCAL is empty -- CODE should NOT run */
    testdbPutFieldOk("test:popt_empty.PROC", DBF_LONG, 1);
    /* VAL should remain 0 (never processed) */
    testdbGetFieldEqual("test:popt_empty.VAL", DBF_DOUBLE, 0.0);
}

static void testPcalChangedFlag(void)
{
    testDiag("===== luascriptRecord: PCAL changed flag =====");

    /* Set A to a value, then process the conditional record */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 5.0);
    testdbPutFieldOk("test:popt_cond.PROC", DBF_LONG, 1);
    double val1;
    testdbGetFieldEqual("test:popt_cond.VAL", DBF_DOUBLE, 6.0);

    /* Set A to the SAME value -- _A should be false */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 5.0);
    testdbPutFieldOk("test:popt_cond.PROC", DBF_LONG, 1);
    /* VAL unchanged because _A was false */
    testdbGetFieldEqual("test:popt_cond.VAL", DBF_DOUBLE, 6.0);
}

static void testReloAlways(void)
{
    testDiag("===== luascriptRecord: RELO Every Processing =====");

    /* Each PROC recreates the state; result must still be A+1. */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 7.0);
    testdbPutFieldOk("test:relo_always.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:relo_always.VAL", DBF_DOUBLE, 8.0);

    /* Change A, reprocess -- state is recreated again, still correct. */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 20.0);
    testdbPutFieldOk("test:relo_always.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:relo_always.VAL", DBF_DOUBLE, 21.0);

    /* Third reprocessing to be sure the recreate path is stable. */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 0.0);
    testdbPutFieldOk("test:relo_always.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:relo_always.VAL", DBF_DOUBLE, 1.0);
}

static void testReloFile(void)
{
    testDiag("===== luascriptRecord: RELO with file-based script =====");

    /* RELO=Always reloads the file-based script each process. */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 4.0);
    testdbPutFieldOk("test:setB", DBF_DOUBLE, 9.0);
    testdbPutFieldOk("test:relo_file.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:relo_file.VAL", DBF_DOUBLE, 13.0);

    testdbPutFieldOk("test:setA", DBF_DOUBLE, 100.0);
    testdbPutFieldOk("test:setB", DBF_DOUBLE, 1.0);
    testdbPutFieldOk("test:relo_file.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:relo_file.VAL", DBF_DOUBLE, 101.0);
}

static void testPcalError(void)
{
    testDiag("===== luascriptRecord: PCAL error =====");

    testdbPutFieldOk("test:popt_err.PROC", DBF_LONG, 1);

    /* ERR field should be populated with PCAL error */
    DBADDR addr;
    if (dbNameToAddr("test:popt_err.ERR", &addr) == 0)
    {
        char err_msg[256];
        long nElements = 1;
        dbGetField(&addr, DBR_STRING, err_msg, NULL, &nElements, NULL);
        testOk(strlen(err_msg) > 0, "ERR field populated with PCAL error: '%s'", err_msg);
    }
    else
    {
        testFail("Could not find test:popt_err.ERR");
    }

    /* VAL should remain 0 (CODE never ran) */
    testdbGetFieldEqual("test:popt_err.VAL", DBF_DOUBLE, 0.0);
}


/* ---- Issue 3: pcalRef must not go stale across a state swap ---- */

/* Deterministic demonstration of the hazard the fix prevents: a registry
 * ref number obtained from one state, if luaL_unref'd against a DIFFERENT
 * state, corrupts an unrelated slot in that other state's registry.
 *
 * This mirrors exactly what compilePcal() did after a RELO swap when
 * pvt->pcalRef was carried over from the old state: luaL_unref(newState,
 * staleRef) discards whatever the new state had stored at that slot and
 * puts the slot on the free list, so a subsequent luaL_ref hands the same
 * slot out again -- two independent refs aliasing one registry slot.
 *
 * The test shows the aliasing concretely (not relying on a crash), so it
 * documents why the swap path must reset pcalRef to LUA_NOREF.
 */
static void testStaleRegistryRefAliases(void)
{
    testDiag("===== Issue 3: stale registry ref aliases a slot in another state =====");

    lua_State* oldState = luaCreateState();
    lua_State* newState = luaCreateState();

    /* Obtain a ref number in the old state (stands in for pcalRef). */
    lua_pushstring(oldState, "old-pcal-chunk");
    int staleRef = luaL_ref(oldState, LUA_REGISTRYINDEX);
    testOk(staleRef != LUA_NOREF && staleRef != LUA_REFNIL,
           "obtained a registry ref in the old state (ref=%d)", staleRef);

    /* In the new state, store a sentinel at that SAME ref number so we can
     * observe whether a stale unref clobbers it. Fill the free list up to
     * staleRef by taking refs until luaL_ref returns staleRef. */
    int got = LUA_NOREF;
    int guard = 0;
    while (got != staleRef && guard++ < 1000)
    {
        lua_pushfstring(newState, "slot-%d", guard);
        got = luaL_ref(newState, LUA_REGISTRYINDEX);
    }
    testOk(got == staleRef,
           "reserved the same ref number in the new state (ref=%d)", got);

    /* Confirm the sentinel is retrievable before the stale unref. */
    lua_rawgeti(newState, LUA_REGISTRYINDEX, staleRef);
    int beforeType = lua_type(newState, -1);
    lua_pop(newState, 1);
    testOk(beforeType == LUA_TSTRING,
           "new state slot holds the sentinel before the stale unref");

    /* The bug: unref the OLD state's ref number against the NEW state. */
    luaL_unref(newState, LUA_REGISTRYINDEX, staleRef);

    /* The slot is now free; the next luaL_ref reclaims it, aliasing the
     * number a caller might still believe points at the sentinel. */
    lua_pushstring(newState, "unrelated-later-value");
    int reclaimed = luaL_ref(newState, LUA_REGISTRYINDEX);
    testOk(reclaimed == staleRef,
           "a later luaL_ref reclaimed the clobbered slot (ref=%d) -- "
           "proves the aliasing", reclaimed);

    luaStateUnref(oldState);
    luaStateUnref(newState);
}

/* ---- Issue 2: reload-in-place for a shared (named) state ---- */

/* Resolve a luascript record and return its current lua_State*. */
static lua_State* ownerState(const char* pvname)
{
    DBADDR addr;
    if (dbNameToAddr(pvname, &addr) != 0) { return NULL; }
    luascriptRecord* rec = (luascriptRecord*) addr.precord;
    return (lua_State*) rec->state;
}

/* When a luascript owns its state AND the running script has named that
 * state (making it shared), a RELO=Every Processing reload must NOT swap
 * record->state to a fresh state -- that would orphan every other user
 * that reached the state via the name. The reload must happen in place on
 * the same lua_State so all users stay in sync.
 *
 * shared_owner's script (shared_bump) calls luaNameState('issue2_shared')
 * and bumps a run counter each process. We stand in for a DTYP consumer
 * by attaching a Protocol to the named state, then confirm that after a
 * reload: (a) the luascript's state pointer is unchanged, and (b) the
 * attached consumer still sees the SAME state the luascript is using.
 */
static void testReloSharedStateInPlace(void)
{
    testDiag("===== Issue 2: RELO reload-in-place on a shared (named) state =====");

    /* First process: the script names its own state and sets run_count=1. */
    testdbPutFieldOk("test:shared_owner.PROC", DBF_LONG, 1);

    lua_State* before = ownerState("test:shared_owner");
    testOk(before != NULL, "shared_owner has a state after first process");

    lua_State* named = luaFindState("issue2_shared");
    testOk(named == before,
           "named 'issue2_shared' resolves to the owner's state");

    /* Stand in for a DTYP consumer sharing the state via the name. */
    Protocol* consumer = NULL;
    {
        struct link l;
        memset(&l, 0, sizeof(l));
        l.type = INST_IO;
        l.value.instio.string = (char*) "issue2_shared get_run_count";
        consumer = parseINPOUT(&l);
    }
    testOk(consumer != NULL && consumer->state == before,
           "consumer Protocol attached to the shared state");

    /* Second process: RELO=Every Processing triggers a reload. Because
     * the state is shared, the reload must stay on the same state. */
    testdbPutFieldOk("test:shared_owner.PROC", DBF_LONG, 1);

    lua_State* after = ownerState("test:shared_owner");

    testOk(after == before,
           "owner's state pointer unchanged across reload "
           "(before=%p after=%p)", (void*) before, (void*) after);

    if (consumer)
    {
        testOk(consumer->state == after,
               "consumer still shares the owner's current state after reload");
    }

    /* After a reload-in-place the counter should have advanced to 2 in
     * the one shared state (both the owner and the consumer observe it). */
    if (after)
    {
        LuaStateGuard guard(after);
        lua_getglobal(after, "run_count");
        lua_Integer rc = lua_tointeger(after, -1);
        lua_pop(after, 1);
        testOk(rc == 2,
               "shared run_count advanced to 2 after reload, got %d",
               (int) rc);
    }

    if (consumer)
    {
        luaStateUnref(consumer->state);
        delete consumer;
    }

    /* E2: the reload-on-shared-state demotion is warn-only -- the record
     * keeps working and must NOT be driven into an alarm state. */
    testdbGetFieldEqual("test:shared_owner.SEVR", DBF_SHORT, (int) NO_ALARM);

    /* A further reload still tracks the shared counter (run 3) and the
     * one-time warning latch must not change the result. */
    testdbPutFieldOk("test:shared_owner.PROC", DBF_LONG, 1);
    if (after)
    {
        LuaStateGuard guard(after);
        lua_getglobal(after, "run_count");
        lua_Integer rc = lua_tointeger(after, -1);
        lua_pop(after, 1);
        testOk(rc == 3,
               "shared run_count advanced to 3 on third process, got %d",
               (int) rc);
    }
}

/* ---- Description-field alias globals ---- */

/* Whether a global of the given name exists (is non-nil) in the record's
 * current state. */
static bool aliasExists(const char* pvname, const char* global)
{
    lua_State* state = ownerState(pvname);
    if (state == NULL) { return false; }

    LuaStateGuard guard(state);
    lua_getglobal(state, global);
    bool present = !lua_isnil(state, -1);
    lua_pop(state, 1);
    return present;
}

/* An input whose description field is a valid Lua identifier is exposed as
 * a same-named global, in addition to the canonical A..J / AA..JJ. A
 * description that is not a valid identifier creates no alias. Duplicate
 * and canonical-colliding descriptions are rejected (first-claim-wins /
 * built-in protected) so an alias can never shadow a name scripts rely on.
 */
static void testDescriptionAliases(void)
{
    testDiag("===== Description-field alias globals =====");

    /* Numeric alias: ADSC="temperature", CODE returns temperature + 1. A
     * working alias is required for the arithmetic to be correct. */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 20.0);
    testdbPutFieldOk("test:alias_num.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:alias_num.VAL", DBF_DOUBLE, 21.0);
    testOk(aliasExists("test:alias_num", "temperature"),
           "numeric alias 'temperature' global is set");
    testOk(aliasExists("test:alias_num", "A"),
           "canonical 'A' global is still set alongside the alias");

    /* String alias: AADN="label", CODE returns 'hi ' .. label. */
    testdbPutFieldOk("test:setAA", DBF_STRING, "there");
    testdbPutFieldOk("test:alias_str.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:alias_str.SVAL", DBF_STRING, "hi there");
    testOk(aliasExists("test:alias_str", "label"),
           "string alias 'label' global is set");

    /* Non-identifier description ("deg C") creates no alias; canonical A
     * still works so CODE (return A) yields the input value. */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 7.0);
    testdbPutFieldOk("test:alias_badid.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:alias_badid.VAL", DBF_DOUBLE, 7.0);
    testOk(!aliasExists("test:alias_badid", "deg C"),
           "invalid-identifier description creates no alias global");

    /* Duplicate alias name: both ADSC and BDSC request "dup". First field
     * (A) wins, so the alias resolves to A's value, not B's. */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 11.0);
    testdbPutFieldOk("test:setB", DBF_DOUBLE, 99.0);
    testdbPutFieldOk("test:alias_dup.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:alias_dup.VAL", DBF_DOUBLE, 11.0);

    /* Canonical collision: BDSC="A" must not overwrite the built-in A
     * global, so CODE (return A) stays the input value. */
    testdbPutFieldOk("test:setA", DBF_DOUBLE, 42.0);
    testdbPutFieldOk("test:alias_canon.PROC", DBF_LONG, 1);
    testdbGetFieldEqual("test:alias_canon.VAL", DBF_DOUBLE, 42.0);
}

MAIN(luaScriptTest)
{
    testPlan(0);

    testdbPrepare();

    testdbReadDatabase("luaTest.dbd", NULL, NULL);
    luaTest_registerRecordDeviceDriver(pdbbase);

    epicsEnvSet("LUA_SCRIPT_PATH", "..");
    testdbReadDatabase("luaScriptTest.db", "..", "P=test:");

    eltc(0);
    testIocInitOk();
    eltc(1);

    /* Initialize waveform test data (replaces JSON INP syntax for 3.15 compat) */
    {
        DBADDR addr;
        double dvals[] = {1.0, 2.0, 3.0, 4.0, 5.0};
        dbNameToAddr("test:double_wf", &addr);
        dbPutField(&addr, DBF_DOUBLE, dvals, 5);

        epicsInt32 ivals[] = {10, 20, 30, 40, 50};
        dbNameToAddr("test:int_wf", &addr);
        dbPutField(&addr, DBF_LONG, ivals, 5);

        char cvals[] = {72, 101, 108, 108, 111};  /* "Hello" */
        dbNameToAddr("test:char_wf", &addr);
        dbPutField(&addr, DBF_CHAR, cvals, 5);

        char svals[3][MAX_STRING_SIZE];
        memset(svals, 0, sizeof(svals));
        strncpy(svals[0], "alpha", MAX_STRING_SIZE - 1);
        strncpy(svals[1], "beta",  MAX_STRING_SIZE - 1);
        strncpy(svals[2], "gamma", MAX_STRING_SIZE - 1);
        dbNameToAddr("test:string_wf", &addr);
        dbPutField(&addr, DBF_STRING, svals, 3);

        /* 10 elements each: 1..10 sums to 55. Large NELM so a
         * createTable<T>/DBR size mismatch (#8) overruns observably. */
        epicsInt16 svals16[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        dbNameToAddr("test:short_wf", &addr);
        dbPutField(&addr, DBF_SHORT, svals16, 10);

        epicsFloat32 fvals[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        dbNameToAddr("test:float_wf", &addr);
        dbPutField(&addr, DBF_FLOAT, fvals, 10);
    }

    testNumericReturn();
    testBooleanReturn();
    testStringReturn();
    testTableReturn();
    testErrorHandling();
    testErrorColonPreserved();
    testFileBasedScript();
    testStringInputs();
    testAsyncProcessing();
    testUdfClearing();
    testCalcAlarmOnError();
    testHihiAlarm();
    testHighAlarm();
    testLowAlarm();
    testLoloAlarm();
    testNoAlarm();

    /* Array I/O */
    testDoubleArrayInput();
    testIntArrayInput();
    testCharArrayInput();
    testStringArrayInput();
    testShortArrayInput();
    testFloatArrayInput();
    testArrayOutput();
    testStringArrayOutput();
    testTablePromote();
    testTableInteger();
    testTableHole();
    testTableCoerce();

    /* Async processing */
    testAsyncSameResult();
    testAsyncPactClears();
    testAsyncError();

    /* IVOA */
    testIvoaContinue();
    testIvoaDontDrive();
    testIvoaSetToIvov();
    testIvoaNoEffectOnSuccess();

    /* OOPT */
    testOoptNever();

    /* POPT/PCAL */
    testPoptAlways();
    testPoptConditional();
    testPcalEmpty();
    testPcalChangedFlag();
    testPcalError();

    /* RELO (state reload) */
    testReloAlways();
    testReloFile();

    /* Issue 3: pcalRef must not go stale across a state swap */
    testStaleRegistryRefAliases();

    /* Issue 2: reload-in-place on a shared (named) state */
    testReloSharedStateInPlace();

    /* Description-field alias globals */
    testDescriptionAliases();

    testIocShutdownOk();
    testdbCleanup();

    return testDone();
}
