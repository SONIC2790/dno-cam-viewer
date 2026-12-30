#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
exec bash packaging/build-rpm-production.sh "$@"
