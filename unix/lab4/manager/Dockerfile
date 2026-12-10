FROM debian:bookworm-slim AS builder
RUN apt-get update && apt-get install -y --no-install-recommends \
    gcc libc6-dev librabbitmq-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY manager.c .
RUN gcc -O2 -Wall -Wextra -o manager manager.c -lrabbitmq -lpthread

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    librabbitmq4 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /app
COPY --from=builder /src/manager .
EXPOSE 8080
CMD ["./manager"]