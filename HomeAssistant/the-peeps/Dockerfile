FROM python:3.14-alpine
RUN apk add --no-cache ffmpeg && pip install --no-cache-dir aiohttp==3.14.1
COPY app /opt/app
WORKDIR /opt/app
ENV PYTHONUNBUFFERED=1 PYTHONDONTWRITEBYTECODE=1
HEALTHCHECK --start-period=30s --start-interval=2s --interval=60s --timeout=5s \
    CMD wget -q -O /dev/null http://127.0.0.1:8099/health || exit 1
CMD ["python", "peeps.py"]
