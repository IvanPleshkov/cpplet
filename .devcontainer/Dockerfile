# Devcontainer for cpplet: toolchain + gh + Claude Code, non-root,
# default-deny egress firewall (see init-firewall.sh). Modeled on
# anthropics/claude-code/.devcontainer.
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential \
        git \
        gh \
        curl \
        ca-certificates \
        jq \
        less \
        nano \
        clangd \
        iptables \
        ipset \
        dnsutils \
        sudo \
    && rm -rf /var/lib/apt/lists/*

# The non-root user may run ONLY the firewall script as root.
COPY init-firewall.sh /usr/local/bin/init-firewall.sh
RUN chmod 755 /usr/local/bin/init-firewall.sh \
    && echo "ubuntu ALL=(root) NOPASSWD: /usr/local/bin/init-firewall.sh" \
       > /etc/sudoers.d/firewall \
    && chmod 440 /etc/sudoers.d/firewall

# Mount points for named volumes (devcontainer.json) so logins and shell
# history survive container rebuilds. Created here so the volumes inherit
# non-root ownership on first use.
RUN mkdir -p /home/ubuntu/.claude /home/ubuntu/.config/gh /commandhistory \
    && touch /commandhistory/.bash_history \
    && chown -R ubuntu:ubuntu /home/ubuntu/.claude /home/ubuntu/.config /commandhistory
ENV HISTFILE=/commandhistory/.bash_history \
    PROMPT_COMMAND="history -a"

USER ubuntu

# Claude Code native installer (self-contained, no node needed).
RUN curl -fsSL https://claude.ai/install.sh | bash
ENV PATH=/home/ubuntu/.local/bin:$PATH

WORKDIR /workspaces/cpplet
