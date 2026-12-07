FROM debian:12-slim

RUN apt-get update \
    && apt-get install -y --no-install-recommends build-essential libsdl2-dev libsqlite3-dev libsodium-dev pkg-config \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY . .
RUN make -B bin/server
RUN mkdir -p /var/data

ENV PORT=10000
ENV DB_PATH=/tmp/smallmaze.db
EXPOSE 10000

CMD ["sh", "-c", "./bin/server \"${PORT}\" 0.0.0.0 \"${DB_PATH}\""]
