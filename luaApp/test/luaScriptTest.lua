-- Lua script for luascriptRecord file-based tests

function test_add()
    return A + B
end

-- Array I/O test functions

function arr_sum()
    if type(AA) ~= "table" then return -1 end
    local s = 0
    for _, v in ipairs(AA) do s = s + v end
    return s
end

function arr_count()
    if type(AA) ~= "table" then return -1 end
    return #AA
end

function str_len()
    if type(AA) ~= "string" then return -1 end
    return #AA
end

function str_first()
    if type(AA) ~= "table" then return "" end
    return AA[1] or ""
end

-- Issue 2: a luascript that names its own state and bumps a counter on
-- every run. A DTYP record attaches to the same named state and reads
-- the counter via get_run_count(). With RELO=Every Processing, the two
-- must keep sharing one state (reload-in-place) so the DTYP record sees
-- the luascript's latest run; the old code swapped to a fresh unnamed
-- state, orphaning the DTYP record on a stale state.

run_count = 0

function shared_bump()
    luaNameState('issue2_shared')
    run_count = run_count + 1
    return run_count
end

function get_run_count(record)
    return run_count
end
