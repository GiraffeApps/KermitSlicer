FROM python:3.12-slim

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    PIP_NO_CACHE_DIR=1 \
    KERMIT_PORT=8787 \
    KERMIT_DB=/data/kermit.db \
    KERMIT_DATA_DIR=/data/files

RUN useradd --create-home --uid 10001 kermit \
    && mkdir -p /data /app \
    && chown kermit:kermit /data

WORKDIR /app
COPY requirements.txt .
RUN pip install -r requirements.txt
COPY kermit_server ./kermit_server

USER kermit
VOLUME ["/data"]
EXPOSE 8787

HEALTHCHECK --interval=30s --timeout=5s --start-period=10s \
    CMD python -c "import os, urllib.request; urllib.request.urlopen(f'http://127.0.0.1:{os.environ.get(\"KERMIT_PORT\", \"8787\")}/api/health', timeout=4)"

CMD ["python", "-m", "kermit_server"]
