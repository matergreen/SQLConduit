"""Generate isolated read-workload configuration from integration-test environment variables."""
import json
import os
from pathlib import Path
import sys

driver = sys.argv[2]
prefix, user, port, database = {
    "mysql": ("MYSQL", "root", 3306, "sqlconduit_test"),
    "postgres": ("PG", "postgres", 5432, "postgres"),
    "odbc": ("ODBC", "sa", 1433, "master"),
    "oracle": ("ORACLE", "system", 1521, ""),
}[driver]
environment = "SQLCONDUIT_TEST_" + prefix + "_"
source = {
    "name": "probe", "type": driver,
    "host": os.getenv(environment + "HOST", "127.0.0.1"),
    "port": int(os.getenv(environment + "PORT", str(port))),
    "user": os.getenv(environment + "USER", user),
    "password_env": environment + "PASSWORD",
    "database": os.getenv(environment + "DATABASE", database),
}
if driver == "oracle":
    source["oracle"] = {"service_name": os.getenv(environment + "SERVICE", "FREEPDB1")}
if driver == "odbc":
    source["extra"] = {
        "driver": os.getenv(environment + "DRIVER", "FreeTDS"),
        "savepoint_style": "sqlserver",
    }
    if os.getenv(environment + "CONNECTION_STRING"):
        source["extra"]["connection_string"] = os.environ[environment + "CONNECTION_STRING"]
config = {
    "default_datasource": "probe", "heartbeat_interval_ms": 0,
    "pool": {"min": 0, "max": 4, "borrow_timeout_ms": 30000},
    "async": {"threads": 2, "queue_size": 4096},
    "observability": {"sql_log": {"enabled": False}, "slow_sql": {"enabled": False}},
    "datasources": [source],
}
Path(sys.argv[1]).write_text(json.dumps(config), encoding="utf-8")
