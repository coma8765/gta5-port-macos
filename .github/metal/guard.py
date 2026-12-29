#!/usr/bin/python3
"""Runner job-start allowlist. Do not execute jobs from forks or other workflows."""
import json
import os
import re
import sys

env = os.environ
repo = "coma8765/gta5-port-macos"
ref = env.get('GITHUB_WORKFLOW_REF', '')
if (env.get('GITHUB_REPOSITORY') != repo or env.get('GITHUB_ACTOR') != 'coma8765'
        or env.get("GITHUB_EVENT_NAME") != "pull_request"
        or not re.fullmatch(repo + r'/\.github/workflows/(?:macos|metal)\.yml@refs/pull/[0-9]+/merge', ref)):
    sys.exit("Rejected runner context")
with open(env["GITHUB_EVENT_PATH"]) as f:
    event = json.load(f)
pr = event["pull_request"]
if event.get('action') == 'labeled':
    if '/metal.yml@' not in ref or event['label']['name'] not in ('metal-check', 'metal-photo', 'metal-video'):
        sys.exit('Invalid label request')
elif '/macos.yml@' not in ref or event.get('action') not in ('opened', 'reopened', 'synchronize'):
    sys.exit('Expected the macOS build workflow')
if (pr["head"]["repo"]["full_name"] != repo or pr["user"]["login"] != "coma8765"
        or pr["base"]["ref"] != "master"):
    sys.exit("Only owner PRs in this repository may request the physical GPU")
