#!/usr/bin/env bash
set -euo pipefail

: "${SQLCONDUIT_TEST_ORACLE_PASSWORD:?Set the test database password}"
export SQLCONDUIT_TEST_ORACLE_HOST="${SQLCONDUIT_TEST_ORACLE_HOST:-127.0.0.1}"
export SQLCONDUIT_TEST_ORACLE_SERVICE="${SQLCONDUIT_TEST_ORACLE_SERVICE:-FREEPDB1}"
export LD_LIBRARY_PATH="$ORACLE_HOME/lib:${LD_LIBRARY_PATH:-}"
build=${ORACLE_VALIDATION_BUILD_DIR:-$(mktemp -d /tmp/sqlconduit-oracle-build.XXXXXX)}
cmake -S /source -B "$build" -DCMAKE_BUILD_TYPE=Release \
  -DSQLCONDUIT_ENABLE_ORACLE=ON -DSQLCONDUIT_BUILD_TESTS=ON \
  -DSQLCONDUIT_BUILD_INTEGRATION_TESTS=ON \
  -DSQLCONDUIT_BUILD_BENCHMARKS=ON \
  -DPython3_EXECUTABLE=/usr/bin/python3.9 \
  -DOCI_INCLUDE_DIR="$ORACLE_HOME/rdbms/public" \
  -DOCI_LIBRARY="$ORACLE_HOME/lib/libclntsh.so"
cmake --build "$build" -j2
ctest --test-dir "$build" --output-on-failure --timeout 180
cmake --install "$build" --prefix "$build/install"
cmake -S /source/tests/consumer -B "$build/consumer" \
  -DCMAKE_PREFIX_PATH="$build/install" -DSQLCONDUIT_CONSUMER_COMPONENT=Oracle
cmake --build "$build/consumer" -j2
"$build/consumer/sqlconduit_consumer_smoke"
python3.9 /source/scripts/read_probe_config.py "$build/oracle.json" oracle
for count in 10000 40000; do
  for mode in rows batches; do
    "$build/benchmarks/sqlconduit_read_resources" "$build/oracle.json" "$mode" "$count"
  done
done
"$build/benchmarks/sqlconduit_read_resources" "$build/oracle.json" keyset 10000
"$build/benchmarks/sqlconduit_read_resources" "$build/oracle.json" keyset_batches 10000
for strategy in concurrent sequential; do
  "$build/benchmarks/sqlconduit_read_resources" "$build/oracle.json" pages 10000 32 4 "$strategy"
done
for count in 10000 40000; do
  "$build/benchmarks/sqlconduit_oracle_resources" rows "$count"
  "$build/benchmarks/sqlconduit_oracle_resources" cursor "$count"
done
for concurrency in 1 8 32; do
  "$build/benchmarks/sqlconduit_oracle_resources" pages 10000 "$concurrency"
done
