#!/bin/bash
# Default-deny egress firewall for the cpplet devcontainer.
#
# Outbound traffic is dropped except: loopback, DNS, established
# connections, and hosts on the allowlist below (Anthropic API/auth,
# GitHub, Claude Code telemetry). This is what makes running
# `claude --dangerously-skip-permissions` inside the container a
# contained risk: even fully autonomous, the agent can only reach
# the API and the repo host.
#
# Needs NET_ADMIN + NET_RAW (granted via runArgs in devcontainer.json).
# Runs as root via a single-command sudoers entry (see Dockerfile).
set -euo pipefail

ALLOWED_DOMAINS=(
    # Anthropic: API, OAuth login, telemetry
    api.anthropic.com
    claude.ai
    console.anthropic.com
    statsig.anthropic.com
    statsig.com
    o1158394.ingest.sentry.io
    # GitHub: git push/pull, gh CLI, release downloads
    github.com
    api.github.com
    codeload.github.com
    objects.githubusercontent.com
    raw.githubusercontent.com
)

iptables -F OUTPUT
iptables -F INPUT

ipset destroy allowed-hosts 2>/dev/null || true
ipset create allowed-hosts hash:net

for domain in "${ALLOWED_DOMAINS[@]}"; do
    for ip in $(getent ahostsv4 "$domain" | awk '{print $1}' | sort -u); do
        ipset add allowed-hosts "$ip" -exist
    done
done

# GitHub rotates IPs; its published ranges keep git working when the
# resolved-at-startup addresses go stale.
if meta=$(curl -fsS --max-time 10 https://api.github.com/meta 2>/dev/null); then
    for cidr in $(echo "$meta" | jq -r '(.git + .api + .web)[]' | grep -v ':'); do
        ipset add allowed-hosts "$cidr" -exist
    done
fi

iptables -A INPUT -i lo -j ACCEPT
iptables -A INPUT -m state --state ESTABLISHED,RELATED -j ACCEPT
iptables -P INPUT DROP

iptables -A OUTPUT -o lo -j ACCEPT
iptables -A OUTPUT -m state --state ESTABLISHED,RELATED -j ACCEPT
iptables -A OUTPUT -p udp --dport 53 -j ACCEPT
iptables -A OUTPUT -p tcp --dport 53 -j ACCEPT
iptables -A OUTPUT -m set --match-set allowed-hosts dst -j ACCEPT
iptables -P OUTPUT DROP

# Self-check: allowlisted host reachable, everything else not.
if ! curl -s -o /dev/null --connect-timeout 5 https://api.anthropic.com; then
    echo "init-firewall: WARNING — api.anthropic.com unreachable" >&2
fi
if curl -s -o /dev/null --connect-timeout 3 https://example.com; then
    echo "init-firewall: WARNING — egress NOT blocked (example.com reachable)" >&2
else
    echo "init-firewall: egress locked to allowlist"
fi
