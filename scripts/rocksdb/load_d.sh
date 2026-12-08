#!/bin/bash
set -euo pipefail

YCSB_HOME="/home/syslab/workspace_hwan/YCSB"

WORKLOAD="d"
PHASE="load"

RECORDS=1000000
OPERATIONS=1000000
THREADS=256

# Detect allocator mode
if grep -q '^module_buddy ' /proc/modules; then
    MODE="proposed"
else
    MODE="original"
fi

# RocksDB directory
DB_DIR="/dev/shm/ycsb-buddy-${WORKLOAD}"

echo "========================================"
echo " Phase: $PHASE"
echo " Workload: $WORKLOAD"
echo " Mode: $MODE"
echo " Records: $RECORDS"
echo " Operations: $OPERATIONS"
echo " Threads: $THREADS"
echo " DB: $DB_DIR"
echo "========================================"

if [[ "$PHASE" == "load" ]]; then

    # Fresh database
    rm -rf -- "$DB_DIR"
    mkdir -p "$DB_DIR"

    "$YCSB_HOME/bin/ycsb.sh" load rocksdb \
        -s \
        -P "$YCSB_HOME/workloads/myworkloada" \
        -p rocksdb.dir="$DB_DIR" \
        -p recordcount="$RECORDS" \
        -threads "$THREADS"

else

    # Check database
    if [[ ! -f "$DB_DIR/CURRENT" ]]; then
        echo "ERROR: Database not found."
        echo "Run load_${WORKLOAD}.sh first."
        exit 1
    fi

    "$YCSB_HOME/bin/ycsb.sh" run rocksdb \
        -s \
        -P "$YCSB_HOME/workloads/myworkload$WORKLOAD" \
        -p rocksdb.dir="$DB_DIR" \
        -p recordcount="$RECORDS" \
        -p operationcount="$OPERATIONS" \
        -threads "$THREADS"

fi

echo "========================================"
echo " COMPLETED: $PHASE / $WORKLOAD / $MODE"
echo "========================================"
