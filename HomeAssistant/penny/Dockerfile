FROM ghcr.io/astral-sh/uv:0.11 AS uv

FROM ghcr.io/open-webui/open-webui:v0.14.3-slim

COPY --from=uv /uv /usr/local/bin/uv
ENV UV_PYTHON_INSTALL_DIR=/opt/python UV_LINK_MODE=copy UV_COMPILE_BYTECODE=1 UV_NO_CACHE=1

# The slim image cannot search files that are added to a chat. These parts are enough for
# that, as OpenRouter makes the embeddings, and are a fraction of the size of the full image.
RUN grep -E '^(chromadb|pypdf|pandas|python-calamine|azure-storage-blob|google-cloud-storage)==' /app/backend/requirements.txt > /tmp/more.txt \
    && uv pip install -q --system -r /tmp/more.txt -c /app/backend/requirements-slim.lock \
    && rm /tmp/more.txt
ENV USE_SLIM_DOCKER=false

# Listen on IPv6 too, which browsers use for homeassistant.local. An empty host means both.
RUN sed -i 's/^HOST=.*/HOST=""/' /app/backend/start.sh && grep -q '^HOST=""$' /app/backend/start.sh

# The speech model and voice can also be chosen in Open WebUI, and are the only settings of its
# own that it keeps. The rest come from the options each time.
RUN F=/app/backend/open_webui/models/config.py \
    && sed -i "s/^    def persistent_enabled_for(cls, key: str) -> bool:$/&\n        if key in ('audio.tts.model', 'audio.tts.voice'):\n            return True/" "$F" \
    && grep -q "^        if key in ('audio.tts.model', 'audio.tts.voice'):$" "$F" && python -m py_compile "$F"

# Home Assistant's MCP server needs a newer Python than OpenJarvis allows, so each has its own.
RUN uv venv -q --python 3.14 /opt/ha-mcp \
    && uv pip install -q --python /opt/ha-mcp/bin/python ha-mcp==9.5.0

# OpenJarvis (Stanford) and Harness² (Google), at the exact versions this was built against.
ARG OPENJARVIS=a0b64b0bcf1986d20133c65fa3b7a4b57904e27d
ARG HARNESS2=6868817518876de8fd170c6a8354daca273b6191
RUN uv venv -q --python /usr/local/bin/python3.12 /opt/jarvis \
    && SETUPTOOLS_SCM_PRETEND_VERSION=1.0.4 uv pip install -q --python /opt/jarvis/bin/python \
        lameenc==1.9.0 \
        "openjarvis[server] @ https://github.com/open-jarvis/OpenJarvis/archive/${OPENJARVIS}.tar.gz" \
        "harness2 @ https://github.com/google-research/harness2/archive/${HARNESS2}.tar.gz"

COPY app /opt/app
# Open WebUI loads this empty file so that a page can be added to.
COPY app/loader.js /app/build/static/loader.js
# Phones with the Penny app wait here for what the assistant wants to say.
COPY app/phone_route.py /app/backend/open_webui/penny_phones.py
RUN printf '\n\nfrom open_webui import penny_phones\n\npenny_phones.add(app)\n' >> /app/backend/open_webui/main.py \
    && python -m py_compile /app/backend/open_webui/main.py /app/backend/open_webui/penny_phones.py
WORKDIR /opt/app
ENV PYTHONUNBUFFERED=1 PYTHONDONTWRITEBYTECODE=1
ENTRYPOINT []
# Home Assistant shows the app as starting until this passes. It must be a real check: with
# HEALTHCHECK NONE, Home Assistant waits for a result that never comes.
HEALTHCHECK --start-period=300s --start-interval=2s --interval=30s --timeout=10s --retries=5 \
    CMD curl -sf -o /dev/null http://127.0.0.1:3210/health || exit 1
CMD ["/opt/jarvis/bin/python", "start.py"]
