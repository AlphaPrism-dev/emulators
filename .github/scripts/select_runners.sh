#!/usr/bin/env bash
# Assign each CI job to an idle self-hosted runner or to a GitHub-hosted one.
#
# Usage: select_runners.sh OUTPUT:OS:ENABLED [OUTPUT:OS:ENABLED ...]
#   OUTPUT   name of the step output that receives the job's runs-on JSON
#   OS       linux | windows
#   ENABLED  "true" when the job will run in this workflow run; disabled jobs
#            do not take a self-hosted slot
# Jobs are listed in priority order: earlier jobs get idle runners first.
#
# Environment:
#   RUNNER_STATUS_TOKEN  token allowed to list repository runners (optional)
#   REPO                 owner/name
#   ALLOW_SELF_HOSTED    "true" unless the run must stay on GitHub-hosted
#                        runners (for example pull requests from forks)
#   GITHUB_OUTPUT        set by Actions
#
# Self-hosted runners are started manually, so the pool changes from run to
# run. Only runners that are online and not busy count. Jobs that find no idle
# runner go to GitHub-hosted runners and run in parallel with the local ones.
set -euo pipefail

hosted_linux='"ubuntu-latest"'
hosted_windows='"windows-latest"'
self_linux='["self-hosted", "Linux", "X64"]'
self_windows='["self-hosted", "Windows", "X64"]'

idle_linux=0
idle_windows=0
if [[ "${ALLOW_SELF_HOSTED:-false}" != "true" ]]; then
  echo "Self-hosted runners not allowed for this run; using GitHub-hosted runners."
elif [[ -z "${RUNNER_STATUS_TOKEN:-}" ]]; then
  echo "RUNNER_STATUS_TOKEN not set; using GitHub-hosted runners."
else
  resp=$(mktemp)
  code=$(curl -sS -o "$resp" -w "%{http_code}" \
    -H "Authorization: Bearer $RUNNER_STATUS_TOKEN" \
    -H "Accept: application/vnd.github+json" \
    "https://api.github.com/repos/${REPO}/actions/runners?per_page=100" || echo "000")
  echo "Runner API HTTP status: $code"
  if [[ "$code" == "200" ]]; then
    count_idle() {
      jq --arg os "$1" '[.runners[]
        | select(.status == "online" and .busy == false)
        | select([.labels[].name] | index("self-hosted") and index($os) and index("X64"))]
        | length' "$resp"
    }
    idle_linux=$(count_idle Linux)
    idle_windows=$(count_idle Windows)
    jq -r '.runners[] | "  \(.name): \(.status)\(if .busy then " (busy)" else "" end)"' "$resp"
  else
    echo "Runner API lookup failed; using GitHub-hosted runners."
  fi
  rm -f "$resp"
fi
echo "Idle self-hosted runners: linux=$idle_linux windows=$idle_windows"

for spec in "$@"; do
  IFS=: read -r name os enabled <<<"$spec"
  case "$os" in
    linux)   choice=$hosted_linux ;;
    windows) choice=$hosted_windows ;;
    *) echo "unknown OS in '$spec'" >&2; exit 2 ;;
  esac
  if [[ "$enabled" == "true" ]]; then
    if [[ "$os" == linux && $idle_linux -gt 0 ]]; then
      choice=$self_linux; idle_linux=$((idle_linux - 1))
    elif [[ "$os" == windows && $idle_windows -gt 0 ]]; then
      choice=$self_windows; idle_windows=$((idle_windows - 1))
    fi
  fi
  echo "$name -> $choice"
  echo "$name=$choice" >> "$GITHUB_OUTPUT"
done
