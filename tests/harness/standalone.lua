-- Single-script mode smoke test. Run from the repository root:
--   slua-harness tests/harness/standalone.lua
-- Prints "standalone done" on stdout once the main function has finished.

print("standalone start")
ll.Sleep(0.01)
print("standalone done")
