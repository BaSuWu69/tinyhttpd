# tinyhttpd

A small, multithreaded HTTP/1.1 web server written from scratch in C using POSIX sockets and pthreads. It has no dependencies beyond libc.

## Features

- **Thread pool:** the main thread accepts connections and hands them to a fixed pool of worker threads through a bounded, mutex and condition-variable protected queue.
- **HTTP/1.1 keep-alive:** one connection can carry many requests, with a 5-second idle timeout and support for pipelined requests.
- **Static files:** served from a document root with MIME types, `index.html` for folders, and zero-copy `sendfile()`.
- **Security:** blocks path traversal, including URL-encoded `%2e%2e`, by resolving every path with `realpath()` and checking it stays inside the root. It also caps request size and rejects malformed requests.
- **JSON API routes:** `/api/health` (uptime, request count), `/api/time`, and `POST /api/echo`.
- **Methods:** `GET`, `HEAD` and `POST`, with proper `400 / 403 / 404 / 405 / 413` responses.
- **Logging and shutdown:** thread-safe access log, and graceful shutdown on `Ctrl+C` that joins every worker.

## Build and run

```bash
make
./tinyhttpd -p 8080 -t 4 -r ./public
# open http://localhost:8080
```

| Flag | Meaning | Default |
| --- | --- | --- |
| `-p` | Port | `8080` |
| `-t` | Worker threads | `4` |
| `-r` | Document root | `./public` |

Works on Linux. On macOS, swap `sendfile()` for a read/write loop.

## Tests

```bash
make test
```

`tests/smoke.sh` starts the server and checks 12 cases with `curl`: pages, content types, every API route, wrong methods, missing files, both kinds of path traversal, `HEAD`, keep-alive connection reuse, and 200 concurrent requests across the pool. The suite also passes with AddressSanitizer and UndefinedBehaviorSanitizer turned on.

## How a request flows

```
accept() ──► bounded queue ──► worker thread
                                 ├─ read headers (until \r\n\r\n), then the body
                                 ├─ parse method, path, version, headers
                                 ├─ route: /api/* → JSON, else → static file
                                 ├─ write response, log it
                                 └─ keep-alive? loop : close
```
