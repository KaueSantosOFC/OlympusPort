#!/bin/sh
# OlympusPort: from your PS4 dump to the Switch package (gerar.py does it all; this only starts it).
#   ./gerar.sh                    the window
#   ./gerar.sh <dump> [options]   the command line (./gerar.sh --help)
exec python3 "$(dirname "$0")/gerar.py" "$@"
