#!/usr/bin/env bash
# Starts the Mosquitto broker the tests run against, as a daemon, with two listeners:
#   1883 - anonymous clients allowed; a client sending a user name must match the password file
#   1884 - anonymous clients rejected; the password file only
# The password file holds the single test user the authentication tests log in with.
#
# Usage: start_test_broker.sh [--stop-running]
#   --stop-running  stop an already running Mosquitto (e.g. the service the package manager started) first, as
#                   it holds port 1883. Used by CI; on a development machine, stop it yourself or change the ports.
#
# Environment overrides: MQTT_TEST_BROKER_DIR (work folder), MQTT_TEST_PORT_ANONYMOUS, MQTT_TEST_PORT_AUTHENTICATED.

set -euo pipefail

TEST_USERNAME="daq_test_user"
TEST_PASSWORD="daq_test_password"

PORT_ANONYMOUS="${MQTT_TEST_PORT_ANONYMOUS:-1883}"
PORT_AUTHENTICATED="${MQTT_TEST_PORT_AUTHENTICATED:-1884}"
BROKER_DIR="${MQTT_TEST_BROKER_DIR:-${TMPDIR:-/tmp}/daq_mqtt_test_broker}"

find_tool()
{
    local tool="$1"
    if command -v "$tool" > /dev/null 2>&1; then
        command -v "$tool"
        return
    fi
    for dir in /usr/sbin /usr/local/sbin; do
        if [ -x "$dir/$tool" ]; then
            echo "$dir/$tool"
            return
        fi
    done
    if command -v brew > /dev/null 2>&1; then
        local prefix
        prefix="$(brew --prefix mosquitto 2> /dev/null || true)"
        for dir in "$prefix/sbin" "$prefix/bin"; do
            if [ -n "$prefix" ] && [ -x "$dir/$tool" ]; then
                echo "$dir/$tool"
                return
            fi
        done
    fi
    echo "error: $tool not found" >&2
    exit 1
}

wait_for_port()
{
    local port="$1"
    for _ in $(seq 1 50); do
        if (exec 3<> "/dev/tcp/127.0.0.1/$port") 2> /dev/null; then
            return 0
        fi
        sleep 0.1
    done
    return 1
}

MOSQUITTO="$(find_tool mosquitto)"
MOSQUITTO_PASSWD="$(find_tool mosquitto_passwd)"

if [ "${1:-}" = "--stop-running" ]; then
    if command -v systemctl > /dev/null 2>&1 && systemctl is-active --quiet mosquitto 2> /dev/null; then
        sudo systemctl stop mosquitto
    fi
    pkill -x mosquitto 2> /dev/null || sudo pkill -x mosquitto 2> /dev/null || true
    sleep 0.5
fi

mkdir -p "$BROKER_DIR"
rm -f "$BROKER_DIR/passwd" "$BROKER_DIR/mosquitto.log"
# "-c" together with "-b" is not supported by Mosquitto 1.6 - create the file first
touch "$BROKER_DIR/passwd"
"$MOSQUITTO_PASSWD" -b "$BROKER_DIR/passwd" "$TEST_USERNAME" "$TEST_PASSWORD"
chmod 600 "$BROKER_DIR/passwd"

cat > "$BROKER_DIR/mosquitto.conf" << EOF
per_listener_settings true
log_dest file $BROKER_DIR/mosquitto.log

listener $PORT_ANONYMOUS
allow_anonymous true
password_file $BROKER_DIR/passwd

listener $PORT_AUTHENTICATED
allow_anonymous false
password_file $BROKER_DIR/passwd
EOF

# Run as root, Mosquitto drops to the "mosquitto" user, which then has to read the files
if [ "$(id -u)" = "0" ] && id mosquitto > /dev/null 2>&1; then
    chown -R mosquitto "$BROKER_DIR"
fi

"$MOSQUITTO" -c "$BROKER_DIR/mosquitto.conf" -d

for port in "$PORT_ANONYMOUS" "$PORT_AUTHENTICATED"; do
    if ! wait_for_port "$port"; then
        echo "error: the test broker does not listen on port $port" >&2
        cat "$BROKER_DIR/mosquitto.log" >&2 || true
        exit 1
    fi
done

echo "Test broker is running: anonymous allowed on $PORT_ANONYMOUS, authenticated only on $PORT_AUTHENTICATED (config: $BROKER_DIR/mosquitto.conf)"
