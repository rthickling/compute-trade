## @file
# @brief Recipes for preparing a book and injecting one order under the debugger.
# @see docs/debug-scenarios.md for scenario definitions and the attach workflow.

# Build a debug exchange and load a named scenario or JSON file. Leave it running for GDB.
[positional-arguments]
scenario-start scenario: (configure "debug")
    cmake --build --preset debug --target ct_exchange --parallel
    python3 tools/debug_scenario.py start "$1" build/debug/bin/ct_exchange

# Send the scenario's one probe order. Use the socket path printed by scenario-start.
[positional-arguments]
scenario-inject socket:
    python3 tools/debug_scenario.py inject "$1"
