#!/bin/bash
set -eu
read -r token
./config.sh --unattended --url https://github.com/coma8765/gta5-port-macos --token "$token" --name ps5-m1-metal --no-default-labels --labels ps5-metal-m1 --work _work
touch .configured
