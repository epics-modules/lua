-- Fixture for the bare iocsh command resolution test.
--
-- Calls epicsEnvSet (an iocsh command) WITHOUT the iocsh. prefix. This
-- only works when luaRunFile installs the iocsh scope on the run state,
-- letting unqualified names resolve as iocsh commands. The C test reads
-- back LUA_BARE_RF to confirm the command executed.

epicsEnvSet('LUA_BARE_RF', 'bare-ok')
