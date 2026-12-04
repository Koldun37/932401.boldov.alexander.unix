FROM alpine:3.21

WORKDIR /app

COPY worker.sh /app/worker.sh

RUN command -v flock >/dev/null && chmod +x /app/worker.sh && mkdir -p /data

ENTRYPOINT ["/app/worker.sh"]
