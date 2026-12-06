-- Fixture driven by luaShell on the common (default) state (Issue 5).
-- Calls issue5_probe() (registered by the C test) so the test can record
-- the common state's refcount from inside the shell body, and sets a
-- marker global so the C test can confirm the state ran the body and
-- remains usable afterward.
issue5_probe()
issue5_marker = 1
