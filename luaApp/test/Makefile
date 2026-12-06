TOP = ../..
include $(TOP)/configure/CONFIG

USR_CPPFLAGS += -DUSE_TYPED_RSET

# Generate test DBD (merges base + asyn + lua support)
TARGETS += $(COMMON_DIR)/luaTest.dbd
DBDDEPENDS_FILES += luaTest.dbd$(DEP)
luaTest_DBD += base.dbd
luaTest_DBD += asyn.dbd
luaTest_DBD += drvAsynIPPort.dbd
luaTest_DBD += luaSupport.dbd
# int64in/int64out device support (base 7.0+ only)
ifeq ($(BASE_7_0),YES)
luaTest_DBD += luaInt64Support.dbd
endif
TESTFILES += $(COMMON_DIR)/luaTest.dbd

testHarness_SRCS += luaTest_registerRecordDeviceDriver.cpp

PROD_LIBS += lua
PROD_LIBS += asyn
PROD_LIBS += $(EPICS_BASE_IOC_LIBS)

# --- luascriptRecord tests ---
TESTPROD_HOST += luaScriptTest
luaScriptTest_SRCS += luaScriptTest.cpp
luaScriptTest_SRCS += luaTest_registerRecordDeviceDriver.cpp
testHarness_SRCS += luaScriptTest.cpp
TESTFILES += ../luaScriptTest.db
TESTFILES += ../luaScriptTest.lua
TESTS += luaScriptTest

# --- DTYP "lua" device support tests ---
TESTPROD_HOST += luaDtypTest
luaDtypTest_SRCS += luaDtypTest.cpp
luaDtypTest_SRCS += luaTest_registerRecordDeviceDriver.cpp
testHarness_SRCS += luaDtypTest.cpp
TESTFILES += ../luaDtypTest.db
TESTFILES += ../luaDtypTest.lua
# int64in/int64out records only exist on base 7.0+
ifeq ($(BASE_7_0),YES)
TESTFILES += ../luaDtypInt64Test.db
endif
TESTS += luaDtypTest

# --- luaPortDriver tests ---
TESTPROD_HOST += luaPortDriverTest
luaPortDriverTest_SRCS += luaPortDriverTest.cpp
luaPortDriverTest_SRCS += luaTest_registerRecordDeviceDriver.cpp
testHarness_SRCS += luaPortDriverTest.cpp
TESTFILES += ../luaPortDriverTest.db
TESTFILES += ../luaPortDriverTest.lua
TESTFILES += ../luaNewDriverTest.db
TESTFILES += ../luaNewDriverTest.lua
TESTS += luaPortDriverTest

# --- Lua shell tests ---
TESTPROD_HOST += luaShellTest
luaShellTest_SRCS += luaShellTest.cpp
luaShellTest_SRCS += luaTest_registerRecordDeviceDriver.cpp
testHarness_SRCS += luaShellTest.cpp
TESTFILES += ../luaRunFileTest.lua
TESTFILES += ../luaRunFileBareTest.lua
TESTFILES += ../luaPathModule.lua
TESTFILES += ../luaShellCommonStateTest.lua
TESTS += luaShellTest

# --- epics library tests ---
TESTPROD_HOST += luaEpicsTest
luaEpicsTest_SRCS += luaEpicsTest.cpp
luaEpicsTest_SRCS += luaTest_registerRecordDeviceDriver.cpp
testHarness_SRCS += luaEpicsTest.cpp
TESTFILES += ../luaEpicsTest.db
TESTS += luaEpicsTest

# --- event library tests ---
TESTPROD_HOST += luaEventTest
luaEventTest_SRCS += luaEventTest.cpp
luaEventTest_SRCS += luaTest_registerRecordDeviceDriver.cpp
testHarness_SRCS += luaEventTest.cpp
TESTS += luaEventTest

# --- DTYP "lua" concurrency stress test ---
TESTPROD_HOST += luaConcurrencyTest
luaConcurrencyTest_SRCS += luaConcurrencyTest.cpp
luaConcurrencyTest_SRCS += luaTest_registerRecordDeviceDriver.cpp
testHarness_SRCS += luaConcurrencyTest.cpp
TESTFILES += ../luaConcurrencyTest.db
TESTFILES += ../luaConcurrencyTest.lua
TESTS += luaConcurrencyTest

# --- bytestream library tests ---
TESTPROD_HOST += bytestreamTest
bytestreamTest_SRCS += bytestreamTest.cpp
bytestreamTest_SRCS += luaTest_registerRecordDeviceDriver.cpp
testHarness_SRCS += bytestreamTest.cpp
TESTFILES += ../bytestreamTest.lua
TESTFILES += ../../src/libs/bytestream.lua
TESTS += bytestreamTest

# --- Test harness for embedded targets ---
# Not built for vxWorks: several tests use the POSIX two-argument mkdir(),
# which vxWorks does not provide (it declares mkdir(const char *)).
testHarness_SRCS += epicsRunLuaTests.c
luaTestHarness_SRCS += $(testHarness_SRCS)
PROD_RTEMS = luaTestHarness

TESTSCRIPTS_HOST += $(TESTS:%=%.t)

include $(TOP)/configure/RULES
