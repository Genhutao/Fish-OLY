FROM node:22-bookworm-slim AS web
WORKDIR /src/frontend
RUN npm install -g pnpm@9.15.9
COPY frontend/package.json frontend/pnpm-lock.yaml ./
RUN pnpm install --frozen-lockfile
COPY frontend/ ./
RUN pnpm run typecheck && pnpm run build

FROM golang:1.26-bookworm AS server
WORKDIR /src
COPY go.mod go.sum ./
RUN go mod download
COPY *.go schema.sql ./
COPY internal/ internal/
COPY --from=web /src/frontend/dist/ frontend/dist/
RUN CGO_ENABLED=0 go build -mod=readonly -trimpath -buildvcs=false -tags bundle -ldflags="-s -w" -o /out/olyd . \
 && mkdir /out/data && chown 65532:65532 /out/data && chmod 0700 /out/data

FROM gcr.io/distroless/static-debian12:nonroot
COPY --from=server --chown=65532:65532 /out/ /srv/
USER 65532:65532
WORKDIR /srv
VOLUME ["/srv/data"]
EXPOSE 8787
ENTRYPOINT ["/srv/olyd"]
CMD ["-listen", "0.0.0.0:8787"]
