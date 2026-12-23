#!/usr/bin/env bash
set -euo pipefail
build=${READ_VALIDATION_BUILD_DIR:-$(mktemp -d /tmp/sqlconduit-read-build.XXXXXX)}
cmake -S /source -B "$build" -DCMAKE_BUILD_TYPE=Release \
  -DSQLCONDUIT_ENABLE_MYSQL=ON -DSQLCONDUIT_ENABLE_POSTGRES=ON -DSQLCONDUIT_ENABLE_ODBC=ON \
  -DSQLCONDUIT_BUILD_TESTS=ON -DSQLCONDUIT_BUILD_INTEGRATION_TESTS=ON \
  -DSQLCONDUIT_BUILD_BENCHMARKS=ON
cmake --build "$build" -j2
ctest --test-dir "$build" --output-on-failure --timeout 180
cmake --install "$build" --prefix "$build/install"
for component in MySQL Postgres ODBC; do
  cmake -S /source/tests/consumer -B "$build/consumer-$component" \
    -DCMAKE_PREFIX_PATH="$build/install" -DSQLCONDUIT_CONSUMER_COMPONENT="$component"
  cmake --build "$build/consumer-$component" -j2
  "$build/consumer-$component/sqlconduit_consumer_smoke"
done
for driver in mysql postgres odbc; do
  python3 /source/scripts/read_probe_config.py "$build/$driver.json" "$driver"
  for count in 10000 40000; do
    for mode in rows batches; do
      "$build/benchmarks/sqlconduit_read_resources" "$build/$driver.json" "$mode" "$count"
    done
  done
  "$build/benchmarks/sqlconduit_read_resources" "$build/$driver.json" keyset 10000
  "$build/benchmarks/sqlconduit_read_resources" "$build/$driver.json" keyset_batches 10000
  for strategy in concurrent sequential; do
    "$build/benchmarks/sqlconduit_read_resources" "$build/$driver.json" pages 10000 32 4 "$strategy"
  done
done
