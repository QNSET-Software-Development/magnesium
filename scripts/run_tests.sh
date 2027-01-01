#!/bin/bash
# Magnesium Test Runner
# Runs all .mg test files and validates output against expected results.
#
# Usage:
#   ./run_tests.sh            Run all tests
#   ./run_tests.sh -v         Verbose mode (show diff on failure)
#   ./run_tests.sh test_math  Run only tests matching the pattern

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BINARY="$REPO_ROOT/magnesium"
TEST_DIR="$REPO_ROOT/tests"
EXPECTED_DIR="$REPO_ROOT/tests/expected"
TIMEOUT=${TIMEOUT:-10}

# Tests that are not standalone.
SKIP_TESTS=()

# Tests with non-deterministic output.
NONDETERMINISTIC_TESTS=()

VERBOSE=0
FILTER=""

# Parse arguments
for arg in "$@"; do
    case "$arg" in
        -v|--verbose) VERBOSE=1 ;;
        *) FILTER="$arg" ;;
    esac
done

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
CYAN='\033[0;36m'
BOLD='\033[1m'
RESET='\033[0m'

# Counters
PASSED=0
FAILED=0
SKIPPED=0
ERRORS=""

# Check binary exists
if [ ! -x "$BINARY" ]; then
    echo -e "${RED}Error: $BINARY not found or not executable.${RESET}"
    echo "Run 'make' first."
    exit 1
fi

echo -e "${BOLD}Magnesium Test Runner${RESET}"
echo "------------------------------------------------"

is_skipped() {
    local name="$1"
    for skip in "${SKIP_TESTS[@]}"; do
        if [ "$name" = "$skip" ]; then
            return 0
        fi
    done
    return 1
}

is_nondeterministic() {
    local name="$1"
    for nd in "${NONDETERMINISTIC_TESTS[@]}"; do
        if [ "$name" = "$nd" ]; then
            return 0
        fi
    done
    return 1
}

for test_file in "$TEST_DIR"/test_*.mg; do
    test_name=$(basename "$test_file" .mg)

    # Apply filter if provided
    if [ -n "$FILTER" ] && [[ "$test_name" != *"$FILTER"* ]]; then
        continue
    fi

    # Skip module files
    if is_skipped "$test_name"; then
        echo -e "  ${YELLOW}SKIP${RESET}  $test_name (module, not standalone)"
        SKIPPED=$((SKIPPED + 1))
        continue
    fi

    # Non-deterministic tests: just check they run without error
    if is_nondeterministic "$test_name"; then
        if timeout "$TIMEOUT" "$BINARY" "$test_file" > /dev/null 2>&1; then
            echo -e "  ${GREEN}PASS${RESET}  $test_name (non-deterministic, exit code only)"
            PASSED=$((PASSED + 1))
        else
            EXIT_CODE=$?
            if [ "$EXIT_CODE" -eq 124 ]; then
                echo -e "  ${RED}FAIL${RESET}  $test_name (timed out after ${TIMEOUT}s)"
            else
                echo -e "  ${RED}FAIL${RESET}  $test_name (exit code $EXIT_CODE)"
            fi
            FAILED=$((FAILED + 1))
            ERRORS="$ERRORS\n  - $test_name: non-zero exit or timeout"
        fi
        continue
    fi

    expected_file="$EXPECTED_DIR/${test_name}.expected"

    # Check that expected output file exists
    if [ ! -f "$expected_file" ]; then
        echo -e "  ${YELLOW}SKIP${RESET}  $test_name (no expected output file)"
        SKIPPED=$((SKIPPED + 1))
        continue
    fi

    # Run the test and capture combined stdout+stderr. Many negative tests
    # intentionally exit non-zero, so output remains the primary assertion.
    # Use a repo-root-relative path so error messages and imports match expected output.
    relative_test_file="tests/$(basename "$test_file")"
    set +e
    actual=$(cd "$REPO_ROOT" && timeout "$TIMEOUT" ./magnesium "$relative_test_file" 2>&1)
    EXIT_CODE=$?
    set -e
    actual=${actual//$'\r'/}

    # Check for timeout
    if [ "$EXIT_CODE" = "124" ]; then
        echo -e "  ${RED}FAIL${RESET}  $test_name (timed out after ${TIMEOUT}s)"
        FAILED=$((FAILED + 1))
        ERRORS="$ERRORS\n  - $test_name: timed out"
        continue
    fi

    if [ "$EXIT_CODE" -ge 128 ]; then
        SIGNAL=$((EXIT_CODE - 128))
        echo -e "  ${RED}FAIL${RESET}  $test_name (terminated by signal $SIGNAL)"
        FAILED=$((FAILED + 1))
        ERRORS="$ERRORS\n  - $test_name: terminated by signal $SIGNAL"

        if [ "$VERBOSE" -eq 1 ] && [ -n "$actual" ]; then
            echo ""
            echo -e "    ${CYAN}Output:${RESET}"
            echo "$actual" | sed 's/^/    | /'
            echo ""
        fi
        continue
    fi

    expected=$(tr -d '\r' < "$expected_file")

    if [ "$actual" = "$expected" ]; then
        echo -e "  ${GREEN}PASS${RESET}  $test_name"
        PASSED=$((PASSED + 1))
    else
        echo -e "  ${RED}FAIL${RESET}  $test_name"
        FAILED=$((FAILED + 1))
        ERRORS="$ERRORS\n  - $test_name: output mismatch"

        if [ "$VERBOSE" -eq 1 ]; then
            echo ""
            echo -e "    ${CYAN}Expected:${RESET}"
            echo "$expected" | sed 's/^/    | /'
            echo -e "    ${CYAN}Actual:${RESET}"
            echo "$actual" | sed 's/^/    | /'
            echo -e "    ${CYAN}Diff:${RESET}"
            diff <(echo "$expected") <(echo "$actual") | sed 's/^/    /' || true
            echo ""
        fi
    fi
done

# Exercise the file-loading path with a byte sequence that cannot be stored in
# a normal tracked text fixture. The CLI must reject the whole source instead
# of silently compiling only the prefix before the NUL.
CLI_NUL_TEST="test_cli_embedded_nul"
if [ -z "$FILTER" ] || [[ "$CLI_NUL_TEST" == *"$FILTER"* ]]; then
    NUL_FILE=$(mktemp "${TMPDIR:-/tmp}/magnesium-nul.XXXXXX.mg")
    printf 'print("before")\0print("after")\n' > "$NUL_FILE"
    set +e
    NUL_OUTPUT=$(timeout "$TIMEOUT" "$BINARY" "$NUL_FILE" 2>&1)
    NUL_EXIT_CODE=$?
    set -e
    case "$NUL_FILE" in
        "${TMPDIR:-/tmp}"/magnesium-nul.*.mg) rm -f -- "$NUL_FILE" ;;
        *) echo "Refusing to remove unexpected temporary path: $NUL_FILE" >&2 ;;
    esac

    if [ "$NUL_EXIT_CODE" -eq 65 ] &&
            [[ "$NUL_OUTPUT" == *"contains a NUL byte"* ]] &&
            [[ "$NUL_OUTPUT" != *"before"* ]] &&
            [[ "$NUL_OUTPUT" != *"after"* ]]; then
        echo -e "  ${GREEN}PASS${RESET}  $CLI_NUL_TEST"
        PASSED=$((PASSED + 1))
    else
        echo -e "  ${RED}FAIL${RESET}  $CLI_NUL_TEST"
        FAILED=$((FAILED + 1))
        ERRORS="$ERRORS\n  - $CLI_NUL_TEST: expected exit 65 and embedded-NUL diagnostic"
        if [ "$VERBOSE" -eq 1 ]; then
            echo "    exit code: $NUL_EXIT_CODE"
            printf '%s\n' "$NUL_OUTPUT" | sed 's/^/    | /'
        fi
    fi
fi

# --timeout stops a script that never finishes with a deadline error.
CLI_TIMEOUT_TEST="test_cli_timeout"
if [ -z "$FILTER" ] || [[ "$CLI_TIMEOUT_TEST" == *"$FILTER"* ]]; then
    set +e
    TIMEOUT_OUTPUT=$(cd "$REPO_ROOT" && timeout "$TIMEOUT" "$BINARY" --timeout 100 \
        tests/fixtures/infinite_child.mg 2>&1)
    TIMEOUT_EXIT_CODE=$?
    set -e

    if [ "$TIMEOUT_EXIT_CODE" -eq 70 ] &&
            [[ "$TIMEOUT_OUTPUT" == *"Execution deadline exceeded"* ]]; then
        echo -e "  ${GREEN}PASS${RESET}  $CLI_TIMEOUT_TEST"
        PASSED=$((PASSED + 1))
    else
        echo -e "  ${RED}FAIL${RESET}  $CLI_TIMEOUT_TEST"
        FAILED=$((FAILED + 1))
        ERRORS="$ERRORS\n  - $CLI_TIMEOUT_TEST: expected exit 70 and a deadline error"
        if [ "$VERBOSE" -eq 1 ]; then
            echo "    exit code: $TIMEOUT_EXIT_CODE"
            printf '%s\n' "$TIMEOUT_OUTPUT" | sed 's/^/    | /'
        fi
    fi
fi

# --timeout also stops a script that is waiting in vm.join for a child that
# never finishes.
CLI_TIMEOUT_JOIN_TEST="test_cli_timeout_join"
if [ -z "$FILTER" ] || [[ "$CLI_TIMEOUT_JOIN_TEST" == *"$FILTER"* ]]; then
    set +e
    JOIN_OUTPUT=$(cd "$REPO_ROOT" && timeout "$TIMEOUT" "$BINARY" --timeout 100 \
        tests/fixtures/join_infinite_child.mg 2>&1)
    JOIN_EXIT_CODE=$?
    set -e

    if [ "$JOIN_EXIT_CODE" -eq 70 ] &&
            [[ "$JOIN_OUTPUT" == *"Execution deadline exceeded"* ]] &&
            [[ "$JOIN_OUTPUT" != *"not reached"* ]]; then
        echo -e "  ${GREEN}PASS${RESET}  $CLI_TIMEOUT_JOIN_TEST"
        PASSED=$((PASSED + 1))
    else
        echo -e "  ${RED}FAIL${RESET}  $CLI_TIMEOUT_JOIN_TEST"
        FAILED=$((FAILED + 1))
        ERRORS="$ERRORS\n  - $CLI_TIMEOUT_JOIN_TEST: expected exit 70 and a deadline error while joining"
        if [ "$VERBOSE" -eq 1 ]; then
            echo "    exit code: $JOIN_EXIT_CODE"
            printf '%s\n' "$JOIN_OUTPUT" | sed 's/^/    | /'
        fi
    fi
fi

# --memory-limit stops a script that keeps what it allocates with a
# MemoryError, and lets one that only churns through garbage finish.
CLI_MEMORY_TEST="test_cli_memory_limit"
if [ -z "$FILTER" ] || [[ "$CLI_MEMORY_TEST" == *"$FILTER"* ]]; then
    set +e
    MEMORY_OUTPUT=$(cd "$REPO_ROOT" && timeout "$TIMEOUT" "$BINARY" --memory-limit 16 \
        tests/fixtures/memory_hog.mg 2>&1)
    MEMORY_EXIT_CODE=$?
    set -e

    if [ "$MEMORY_EXIT_CODE" -eq 70 ] &&
            [[ "$MEMORY_OUTPUT" == *"Memory limit of 16777216 bytes exceeded"* ]]; then
        echo -e "  ${GREEN}PASS${RESET}  $CLI_MEMORY_TEST"
        PASSED=$((PASSED + 1))
    else
        echo -e "  ${RED}FAIL${RESET}  $CLI_MEMORY_TEST"
        FAILED=$((FAILED + 1))
        ERRORS="$ERRORS\n  - $CLI_MEMORY_TEST: expected exit 70 and a memory limit error"
        if [ "$VERBOSE" -eq 1 ]; then
            echo "    exit code: $MEMORY_EXIT_CODE"
            printf '%s\n' "$MEMORY_OUTPUT" | sed 's/^/    | /'
        fi
    fi
fi

CLI_CHURN_TEST="test_cli_memory_limit_churn"
if [ -z "$FILTER" ] || [[ "$CLI_CHURN_TEST" == *"$FILTER"* ]]; then
    set +e
    CHURN_OUTPUT=$(cd "$REPO_ROOT" && timeout "$TIMEOUT" "$BINARY" --memory-limit 16 \
        tests/fixtures/memory_churn.mg 2>&1)
    CHURN_EXIT_CODE=$?
    set -e

    if [ "$CHURN_EXIT_CODE" -eq 0 ] && [ "$CHURN_OUTPUT" = "1488890" ]; then
        echo -e "  ${GREEN}PASS${RESET}  $CLI_CHURN_TEST"
        PASSED=$((PASSED + 1))
    else
        echo -e "  ${RED}FAIL${RESET}  $CLI_CHURN_TEST"
        FAILED=$((FAILED + 1))
        ERRORS="$ERRORS\n  - $CLI_CHURN_TEST: expected exit 0 and 1488890"
        if [ "$VERBOSE" -eq 1 ]; then
            echo "    exit code: $CHURN_EXIT_CODE"
            printf '%s\n' "$CHURN_OUTPUT" | sed 's/^/    | /'
        fi
    fi
fi

# The commands that work on scripts instead of running one, on files of their own.
COMMAND_DIR=""

# test_command NAME EXIT_CODE OUTPUT INPUT ARGUMENT...
test_command() {
    local name="$1" expected_exit="$2" expected_output="$3" input="$4"
    shift 4
    if [ -n "$FILTER" ] && [[ "$name" != *"$FILTER"* ]]; then
        return
    fi
    local output exit_code
    set +e
    output=$(cd "$COMMAND_DIR" && printf '%s' "$input" | timeout "$TIMEOUT" "$BINARY" "$@" 2>&1)
    exit_code=$?
    set -e
    if [ "$exit_code" -eq "$expected_exit" ] && [ "$output" = "$expected_output" ]; then
        echo -e "  ${GREEN}PASS${RESET}  $name"
        PASSED=$((PASSED + 1))
    else
        echo -e "  ${RED}FAIL${RESET}  $name"
        FAILED=$((FAILED + 1))
        ERRORS="$ERRORS\n  - $name: expected exit $expected_exit and another output"
        if [ "$VERBOSE" -eq 1 ]; then
            echo "    exit code: $exit_code"
            printf '%s\n' "$output" | sed 's/^/    | /'
        fi
    fi
}

COMMAND_DIR=$(mktemp -d "${TMPDIR:-/tmp}/magnesium-test.XXXXXX")
trap 'case "$COMMAND_DIR" in */magnesium-test.??????) rm -rf -- "$COMMAND_DIR" ;; esac' EXIT
mkdir -p "$COMMAND_DIR/more/expected"
printf 'assert(true)\n' > "$COMMAND_DIR/test_ok.mg"
printf 'if true then\nprint(1)\nend\n' > "$COMMAND_DIR/more/test_wrong.mg"
printf '2\n' > "$COMMAND_DIR/more/expected/test_wrong.expected"

test_command "test_cli_test" 1 "FAIL  more/test_wrong.mg: printed something else
    Line 1 differs.
      expected: 2
      printed:  1
1 passed, 1 failed" "" test
test_command "test_cli_test_one" 0 "ok    test_ok.mg
1 passed" "" test -v test_ok.mg
test_command "test_cli_fmt_check" 1 "Not formatted: more/test_wrong.mg" "" fmt --check .
test_command "test_cli_fmt" 0 "Formatted more/test_wrong.mg" "" fmt .
test_command "test_cli_fmt_done" 0 "" "" fmt --check .
test_command "test_cli_fmt_stdin" 0 "loop
    f()
end" "loop
f()
end
" fmt -
test_command "test_cli_repl" 0 "42
\"ab\"" "let x = 2
fn f(n)
  return n * x
end
f(21)
\"ab\"
exit
1
" repl

# Summary
echo "------------------------------------------------"
TOTAL=$((PASSED + FAILED + SKIPPED))
echo -e "${BOLD}Results:${RESET} $TOTAL tests | ${GREEN}$PASSED passed${RESET} | ${RED}$FAILED failed${RESET} | ${YELLOW}$SKIPPED skipped${RESET}"

if [ "$FAILED" -gt 0 ]; then
    echo -e "\n${RED}${BOLD}Failures:${RESET}${ERRORS}"
    echo ""
    exit 1
else
    echo ""
    exit 0
fi
