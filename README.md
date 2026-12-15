# Discord Github Sync

A native C++20 daemon built with [D++](https://github.com/brainboxdotcc/DPP) that synchronizes GitHub Issues and Pull Requests bidirectionally with Discord Forum channels across multiple Discord servers and repositories.

| Project detail | Information |
| --- | --- |
| **Language** | C++20 (`D++ v10.1.7`, `cpp-httplib v0.26.0`, SQLite3, libpq, libmongoc, MariaDB C client, OpenSSL) |
| **License** | [GPL-3.0](./LICENSE) |
| **Author** | [MatiX221](https://github.com/MatiX221) |
| **Deployment** | Multi-stage [Dockerfile](./Dockerfile) + [compose.yaml](./compose.yaml) |
| **Storage** | Persistent SQLite (WAL mode), PostgreSQL, MySQL / MariaDB, or MongoDB via `ISyncDatabase` |
| **Container Image** | [GitHub Packages (`ghcr.io`)](https://github.com/MatiX221/discord-github-sync/pkgs/container/discord-github-sync) (`ghcr.io/matix221/discord-github-sync:latest`) |
| **Hosted App** | [Install GitHub App](https://github.com/apps/matix-discord-sync) · [Invite Discord Bot](https://discord.com/oauth2/authorize?client_id=1580344731412602962&permissions=326954478608&integration_type=0&scope=bot+applications.commands) |

> **First setup:** Discord Forum channels require **Message Content Intent** for live message syncing, and `/bind` requires either a **GitHub App** configuration or a **Personal Access Token (`GITHUB_PAT`)**.

---

## Contents

- [Discord Github Sync](#discord-github-sync)
  - [Contents](#contents)
  - [Features](#features)
    - [Feature notes](#feature-notes)
  - [Hosted Setup (Quick Start)](#hosted-setup-quick-start)
  - [Prerequisites](#prerequisites)
    - [1. Discord Bot Setup](#1-discord-bot-setup)
    - [2. GitHub Authentication Setup](#2-github-authentication-setup)
  - [Environment Variables](#environment-variables)
  - [Bot Commands](#bot-commands)
  - [How Sync & Outage Recovery Work](#how-sync--outage-recovery-work)
  - [Installation & Deployment](#installation--deployment)
    - [Using Docker Compose (Recommended)](#using-docker-compose-recommended)
    - [Using Standalone Docker](#using-standalone-docker)
    - [Building from Source](#building-from-source)
      - [Building with Docker](#building-with-docker)
      - [Building Locally (CMake Presets)](#building-locally-cmake-presets)
    - [Cutting Releases](#cutting-releases)
    - [Reverse Proxy Configuration](#reverse-proxy-configuration)
  - [Troubleshooting](#troubleshooting)
  - [Architecture Overview](#architecture-overview)
  - [License](#license)

---

## Features

| Feature | What it does |
| --- | --- |
| **True Bidirectional Creation** | Opening a GitHub Issue/PR opens a Discord Forum thread; creating a Discord Forum post (or running `/create`) opens a GitHub Issue. |
| **Independent Issue & PR Routing** | Route Issues and Pull Requests to the same Forum channel, two separate Forums, or enable only one entity type per repository. |
| **Multi-Server & Multi-Repo** | Bind multiple GitHub repositories across multiple Discord guilds in one lightweight native process. |
| **Hybrid GitHub Auth (App + PAT)** | Supports centralized GitHub App JWT installation tokens (with OAuth `/bind` ownership checks) alongside host PAT mode. |
| **User Attribution (`/link` + Webhooks)** | GitHub comments mirror to Discord via channel webhooks with the author's GitHub username and avatar; Discord replies post under the user's linked GitHub OAuth account (falling back to attribution header if unlinked). |
| **Edit, Delete & State Mirroring** | Editing or deleting messages/comments, closing/reopening (`/close`, `/reopen`, or archiving/unarchiving threads), and title renames sync in both directions. |
| **Workflow & Label Sync (`/mark`)** | Syncs GitHub labels with Discord Forum tags (auto-creating missing tags up to Discord's 20-tag forum limit) and adds workflow helpers (`todo`, `in progress`, `in review`, `duplicate`). |
| **Discord Rank Permissions (`/ranks`)** | Assign named rank presets (`maintainer`, `triage`, `creator`, `restricted`) or toggle any of the 7 individual flags per Discord role, server-wide or per-repository (`owner/repo`). |
| **Rich Formatting & Image Ordering** | Translates Discord and GitHub Markdown (`\|\|spoilers\|\|` ↔ `<details>`, mentions, task lists, relative repo URLs, HTML `<img>` blocks, code blocks) and splits oversized content safely. |
| **Durable FIFO Outbox Queue** | Persists outbound API operations in SQLite `outbox_jobs` with per-key ordering, rate-limit `Retry-After` handling, and exponential backoff. |
| **Incremental Outage Recovery** | Automatically catches up missed GitHub events (`?since=`) and Discord messages/thread updates (`after=`) on startup, reconnect, and every 5 minutes without bulk-importing old repo history. |

### Feature notes

- **Shared vs. Separate Forums:** If Issues and PRs share the same Forum channel, thread titles are prefixed `[Issue #12]` and `[PR #15]` (otherwise `[#12]`). Creating a manual thread inside a PR-only Forum automatically notices and archives the thread since PRs require a Git branch on GitHub.
- **Duplicate Marking:** Running `/mark status:duplicate duplicate_of:<issue|#thread>` closes the issue with `state_reason: "duplicate"`, posts a clickable `Duplicate of #...` link on GitHub, and posts a clickable `<#thread_id>` reference in Discord.
- **Permission Checks (`/ranks`):** Server Owners, `Administrator`, and `Manage Server` (`MANAGE_GUILD`) always retain full access and control `/ranks`. Out of the box, `@everyone` can create issues (`create_issues`), triage their own threads (`triage_own`), and sync thread replies (`sync_comments`), while administrative/triage-any actions (`manage_bindings`, `import`, `view_status`, `triage_any`) can be delegated to any Discord role (server-wide or per-repo) via `/ranks`. Direct Discord UI thread edits/closes remain unrestricted; only bot commands and Discord → GitHub creation/comment sync are gated by `/ranks`.

---

## Hosted Setup (Quick Start)

If you are connecting repositories to the hosted **matix-discord-sync** instance rather than self-hosting:

1. **Install the GitHub App:** Open [github.com/apps/matix-discord-sync](https://github.com/apps/matix-discord-sync), click **Install** (or **Configure**), choose the target GitHub account/organization, and grant access to **All repositories** or **Only select repositories**.
2. **Invite the Discord Bot & Prepare Forums:** Add the bot to your Discord server using the [Discord Bot Invite Link](https://discord.com/oauth2/authorize?client_id=1580344731412602962&permissions=326954478608&integration_type=0&scope=bot+applications.commands) *(keeps the pre-selected permissions intact)*. Create one or two **Forum** channels (a shared Forum for both Issues & PRs, or separate Forums for each).
3. **Bind Repository:** In Discord, run:
   ```text
   /bind repo:owner/repo issues_channel:#issues-forum prs_channel:#prs-forum
   ```
   *(Use the same Forum channel for both if you want unified tracking, or omit one if you only want Issues or PRs synced.)*
4. **Verify Ownership:** Click the ephemeral **Authorize with GitHub** link returned by `/bind` to confirm you have write/admin access to that repository.
5. **Optional Next Steps:**
   - Run `/import` to backfill existing open or closed Issues and Pull Requests into your Forum.
   - Run `/link` so your Discord issues and replies post natively under your personal GitHub account.
   - Run `/ranks` (Server Admin) to configure role-based presets or individual bot permissions.

> Want to run your own isolated instance? Follow [Prerequisites](#prerequisites) and [Installation & Deployment](#installation--deployment) below.

---

## Prerequisites

### 1. Discord Bot Setup

In the [Discord Developer Portal](https://discord.com/developers/applications):

1. Create an application and copy the **Bot Token** (`DISCORD_TOKEN`).
2. Under **Bot → Privileged Gateway Intents**, enable **Message Content Intent** (required for reading plain messages in Forum threads).
3. Invite the bot to your server with the `bot` and `applications.commands` scopes and these permissions:
   - **Manage Channels** & **View Channels**
   - **Manage Webhooks** *(for author-attributed GitHub → Discord messages and inline images)*
   - **Send Messages** & **Send Messages in Threads**
   - **Create Public Threads** & **Manage Threads**
   - **Manage Messages** & **Read Message History**
   - **Embed Links**

### 2. GitHub Authentication Setup

You can configure a **GitHub App**, a **PAT**, or **both** simultaneously:

#### Option A: GitHub App (Recommended for multi-server hosting & `/link`)

1. Create a GitHub App in **GitHub Settings → Developer settings → GitHub Apps**.
2. Set:
   - **Callback URL:** `https://your-domain.example/oauth/callback`
   - **Webhook URL:** `https://your-domain.example/webhook`
   - **Webhook Secret:** random secret matching `GITHUB_WEBHOOK_SECRET`
3. Grant **Repository permissions**:
   - **Issues:** Read & write
   - **Pull requests:** Read & write
   - **Metadata:** Read-only
4. Subscribe to events: `Issues`, `Issue comment`, `Pull request`, `Installation`, and `Installation repositories`.
5. Generate and download the **Private Key (`.pem`)**, copy the **App ID**, **Client ID**, and **Client Secret**, and install the App on your target repositories.

#### Option B: Personal Access Token (Quick private setup)

1. Generate a fine-grained PAT (`GITHUB_PAT`) with **Issues (Read & write)** and **Pull requests (Read & write)** permissions on your target repositories.
2. Add a webhook in each repository (`https://your-domain.example/webhook`, Content type `application/json`, Secret matching `GITHUB_WEBHOOK_SECRET`, triggering on **Issues**, **Issue comments**, and **Pull requests**).

---

## Environment Variables

Copy [`.env.example`](./.env.example) to `.env` and fill in your values. Startup fails immediately with a clear error if any required variable is missing or malformed.

| Variable | Required | Default | Description |
| --- | --- | --- | --- |
| `DISCORD_TOKEN` | **Yes** | — | Discord bot gateway/REST token. |
| `GITHUB_WEBHOOK_SECRET` | **Yes** | — | Shared secret used to verify `X-Hub-Signature-256` HMAC signatures. |
| `PORT` | No | `8080` | TCP port for the embedded HTTP server (`/webhook`, `/oauth/callback`, `/health`). |
| `WEBHOOK_HOST` | No | `0.0.0.0` | Listen address for the embedded HTTP server. |
| `DB_URI` | No | `/data/sync.db` | SQLite file path or connection URI: PostgreSQL (`postgres://...` / `postgresql://...`), MySQL/MariaDB (`mysql://...` / `mariadb://...`), or MongoDB (`mongodb://...` / `mongodb+srv://...`). Also honors `DB_PATH` if `DB_URI` is unset. |
| `DB_DRIVER` | No | `auto` | Storage backend selector (`auto`, `sqlite`, `postgres`, `postgresql`, `mysql`, `mariadb`, `mongodb`, or `mongo`). When `auto`, inferred automatically from `DB_URI`. |
| `OUTBOX_MAX_RETRIES` | No | `10` | Maximum delivery attempts per queued outbox job before halting that thread's queue. |
| `LOG_LEVEL` | No | `info` | Minimum log severity (`debug`, `info`, `warn`, `error`, or `none`). |
| `LOG_FILE` | No | `<db_dir>/sync.log` or `/data/sync.log` | Log file path (also logs to console). Leave empty for default (`sync.log` alongside SQLite DB or `/data/sync.log`), or set `none`/`off` for console-only logging. |
| `LOG_MAX_SIZE_MB` | No | `10` | Maximum size in MB for the single log file before trimming oldest lines from the top (`0` disables size trimming). |
| `GITHUB_PAT` | Conditional | `""` | GitHub Personal Access Token for PAT auth mode. Required if GitHub App credentials are not set. |
| `GITHUB_APP_ID` | Conditional | `""` | Numeric GitHub App ID. |
| `GITHUB_APP_PRIVATE_KEY_PATH` | Conditional | `""` | Path inside the container/host to the GitHub App `.pem` private key (e.g. `/data/github-app.pem`). |
| `GITHUB_CLIENT_ID` | Conditional | `""` | GitHub App OAuth Client ID (used for `/bind` ownership verification and `/link`). |
| `GITHUB_CLIENT_SECRET` | Conditional | `""` | GitHub App OAuth Client Secret. |
| `PUBLIC_BASE_URL` | Conditional | `""` | Public HTTPS URL of this bot without trailing slash (e.g. `https://sync.example.com`). Required when GitHub App mode is configured. |

---

## Bot Commands

When a Discord server has only **one** bound repository, `repo` options are automatically resolved (and omitted options offer live autocomplete).

| Command | Options | Permissions | Description |
| --- | --- | --- | --- |
| `/bind` | `repo`, `[issues_channel]`, `[prs_channel]`, `[auth]` *(when both App & PAT enabled)* | `manage_bindings` (Admin default) | Links a GitHub `owner/repo` to Forum channel(s). App mode sends an ephemeral OAuth verification link; PAT mode verifies host token write access directly. |
| `/unbind` | `[repo]`, `[channel]`, `[target: all \| issues \| prs]`, `[cleanup: keep \| archive \| delete]` | `manage_bindings` (Admin default) | Removes Issues, PRs, or all routes for a repo/Forum channel. Supports keeping threads paused (`keep`, default), archiving/locking them (`archive`), or deleting them (`delete`). Re-binding kept/archived routes resyncs with GitHub. |
| `/link` | `[action: connect \| status \| unlink]` | Everyone | Connects your GitHub account via OAuth so your Discord issues and replies post natively under your GitHub profile. |
| `/create` | `title`, `[body]`, `[status]`, `[repo]` | `create_issues` (`@everyone` default) | Opens a new GitHub Issue and creates its paired Discord Forum thread (response stays ephemeral to you). |
| `/mark` | `status`, `[target]`, `[duplicate_of]`, `[repo]` | Creator (`triage_own`) or `triage_any` | Updates workflow label (`todo`, `in progress`, `in review`) or closes as `duplicate` with cross-linked Discord thread notice. |
| `/close` | `[reason: completed \| not_planned \| duplicate]` | Creator (`triage_own`) or `triage_any` | Closes the linked GitHub Issue/PR and archives/locks the Discord thread. |
| `/reopen` | — | Creator (`triage_own`) or `triage_any` | Reopens the linked GitHub Issue/PR and unarchives/unlocks the Discord thread. |
| `/status` | `[repo]` | `view_status` (Admin default) | Displays bound repositories, Forum routes, and this server's outbox queue health/halted errors (optionally scoped to a single bound `repo`). |
| `/outbox` | `<list \| retry \| clear>`, `[job_id]`, `[all]`, `[repo]` | `view_status` (`list`) / `manage_bindings` (`retry`, `clear`) | Lists, re-queues (`retry`), or removes (`clear`) halted outbox jobs belonging to this Discord server. |
| `/import` | `[repo]`, `[state: open \| closed \| all]`, `[limit]` | `import` (Admin default) | Backfills up to 100 existing Issues/PRs (and their missing comments) into the bound Forum channels. |
| `/ranks` | `<list \| set-preset \| toggle \| clear>` | `Manage Server` | Configures role/rank presets (`maintainer`, `triage`, `creator`, `restricted`) or individual permission flags (`[repo]` scoped or server-wide), and inspects ON/OFF flags per role. |
| `/help` | `[command]` | Everyone | Shows ephemeral command usage and setup notes. |

---

## How Sync & Outage Recovery Work

- **Echo-Loop Prevention:** Every outgoing sync updates SQLite (`synced_threads`, `synced_messages`, `content_hash`) before dispatching the remote API call, ignoring bot/webhook echoes and unchanged updates.
- **Persistent Outbox:** Outbound Discord and GitHub API calls are serialized per ordering key in `outbox_jobs`, surviving restarts and backing off automatically on HTTP `429` or `5xx` outages.
- **Incremental Recovery (No Blind Full Import):**
  - Newly bound repos seed `sync_checkpoints.last_github_synced_at` to the current time so historical issues are not flooded into Discord unless `/import` is explicitly run.
  - On startup, Discord Gateway reconnect (`on_ready`), and every **5 minutes**, the coordinator checks GitHub `issues?state=all&since=...` and `issues/comments?since=...` (minus a 60-second safety overlap) and polls open Discord threads via `messages_get(..., after=last_discord_message_id)` plus `threads_get_active` to catch up anything missed while offline.
  - Note: GitHub's `since=` endpoints recover missed creations, edits, label updates, and closures, while permanently deleted GitHub comments require the live `issue_comment` (`deleted`) webhook.

---

## Installation & Deployment

### Using Docker Compose (Recommended)

Uses the prebuilt image from [GitHub Packages](https://github.com/MatiX221/discord-github-sync/pkgs/container/discord-github-sync) (`ghcr.io/matix221/discord-github-sync:latest`).

1. Prepare configuration and a persistent data directory (the container runs as unprivileged user `syncbot`, UID/GID `10001`):

   ```bash
   mkdir -p data
   # Download .env.example (or create .env using the variables table above)
   # If using GitHub App mode, place your private key in ./data/github-app.pem
   # Ensure UID 10001 can read/write ./data on Linux hosts:
   chown -R 10001:10001 data
   ```

2. Create a `compose.yaml` file in the same directory:

   ```yaml
   services:
     discord-github-sync:
       image: ghcr.io/matix221/discord-github-sync:latest
       container_name: discord-github-sync
       restart: unless-stopped
       env_file:
         - path: .env
           required: false
       ports:
         - "${PORT:-8080}:${PORT:-8080}"
       volumes:
         - ./data:/data
   ```

3. Pull and start the container:

   ```bash
   docker compose up -d
   ```

4. View logs, update to a newer image, or stop cleanly (traps `SIGTERM` to flush active requests and checkpoint SQLite WAL):

   ```bash
   docker compose logs -f
   docker compose pull && docker compose up -d
   docker compose down
   ```

> **Note:** Mount the entire `/data` directory rather than mounting `sync.db` as a single file, so SQLite WAL sidecar files (`sync.db-wal`, `sync.db-shm`) persist safely.

### Using Standalone Docker

```bash
docker pull ghcr.io/matix221/discord-github-sync:latest

docker run -d \
  --name discord-github-sync \
  --restart unless-stopped \
  --env-file .env \
  -p 8080:8080 \
  -v "$(pwd)/data:/data" \
  ghcr.io/matix221/discord-github-sync:latest
```

---

### Building from Source

#### Building with Docker

Clone the repository, prepare `.env` and `./data` (writable by UID/GID `10001`), then build and run locally with either [compose.yaml](./compose.yaml) or standalone `docker build`:

```bash
# Using Docker Compose
cp .env.example .env
mkdir -p data && chown -R 10001:10001 data
docker compose up -d --build
```

Or with standalone Docker:

```bash
docker build -t discord-github-sync:latest .

docker run -d \
  --name discord-github-sync \
  --restart unless-stopped \
  --env-file .env \
  -p 8080:8080 \
  -v "$(pwd)/data:/data" \
  discord-github-sync:latest
```

#### Building Locally (CMake Presets)

Dependencies required on Linux/MSYS2/Windows: C++20 compiler (`g++` / `clang++` / `MSVC`), CMake `>= 3.22`, Ninja, OpenSSL, PostgreSQL client (`libpq`), MongoDB C driver (`libmongoc` / `libbson`), SQLite3, and MariaDB/MySQL C client (`SQLite3`, `D++`, `cpp-httplib`, and `mariadb-connector-c` are automatically fetched via `FetchContent` if not installed locally).

```bash
# Development build + tests (-O0, debug symbols, -Wall -Wextra -Werror)
cmake --preset debug
cmake --build --preset debug -j
ctest --preset debug

# Optional ASan/UBSan sanitizers in Debug/CI builds:
cmake --preset debug -DENABLE_SANITIZERS=ON
cmake --build --preset debug -j
ctest --preset debug

# Production build (-O2, LTO, stripped binary)
cmake --preset release
cmake --build --preset release -j
```

CLI inspection flags supported by the built binary:

```bash
./build/debug/discord-github-sync --version
./build/debug/discord-github-sync --help
```

### Cutting Releases

Annotated `v*` tags trigger [`.github/workflows/release.yml`](./.github/workflows/release.yml), which builds `ghcr.io/matix221/discord-github-sync:<tag>` (and updates `:latest` on stable releases), attaches provenance/SBOM attestations, and creates a GitHub Release:

```bash
git tag -a v1.0.0 -m "v1.0.0"
git push origin v1.0.0
```

### Reverse Proxy Configuration

Run the container behind a TLS reverse proxy (such as Caddy or Nginx) on your server and set `PUBLIC_BASE_URL` to your external HTTPS URL:

**Caddy example:**

```caddyfile
sync.example.com {
  reverse_proxy 127.0.0.1:8080
}
```

**Nginx example:**

```nginx
server {
    listen 443 ssl http2;
    server_name sync.example.com;

    location / {
        proxy_pass http://127.0.0.1:8080;
        proxy_set_header Host $host;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
    }
}
```

Endpoints exposed by the HTTP server:

- `POST /webhook` — GitHub webhook receiver (`X-Hub-Signature-256` validated)
- `GET /oauth/callback` — GitHub App `/bind` ownership verification & `/link` callback
- `GET /health` and `GET /healthz` — Returns `200 {"status":"ok"}`

---

## Troubleshooting

| Problem | What to check |
| --- | --- |
| **`401 invalid signature` on `/webhook`** | Ensure `GITHUB_WEBHOOK_SECRET` in `.env` matches the secret configured on your GitHub App (and/or repository webhook) with no extra whitespace. |
| **`401: Unauthorized` from Discord on startup** | Verify `DISCORD_TOKEN` is the Bot Token from the Discord Developer Portal (not the OAuth Client Secret). |
| **Discord replies do not sync to GitHub** | Enable **Message Content Intent** under **Bot → Privileged Gateway Intents** in the Discord Developer Portal and verify the bot has thread read/write permissions. |
| **Permission error opening `/data/sync.db` in Docker** | Make sure the host `./data` directory is owned/writable by UID/GID `10001` (`chown -R 10001:10001 data`). |
| **`/bind` says GitHub App installation not found** | Ensure the App is installed on that exact `owner/repo` and wait a moment or check `GITHUB_APP_ID` + `GITHUB_APP_PRIVATE_KEY_PATH`. |
| **Outbox queue halted (`failed > 0` in `/status`)** | Inspect `/status` in Discord or container stdout/stderr logs for the exact HTTP error (for example missing repo permissions or deleted channel). |

---

## Architecture Overview

```text
src/
├── main.cpp                  # Entrypoint, unbuffered stdio, signal handling, lifecycle wiring
├── cli/                      # CLI option handling (--help, --version)
├── config/                   # Typed env loader (AppConfig, ConfigLoader)
├── logging/                  # Thread-safe console & size-capped file Logger
├── models/                   # Domain types, routes, outbox actions, enum codecs
├── storage/                  # ISyncDatabase interface, DatabaseFactory, SQLite, PostgreSQL, MySQL & MongoDB backends
├── auth/                     # PAT, RS256 JWT GitHub App auth, HybridAuthProvider, HMAC check
├── adapters/                 # DiscordAdapter (D++), GitHubClient, WebhookServer (cpp-httplib)
└── sync/                     # SyncCoordinator, OutboxWorker, MarkdownTranslator, TagSyncMapper
```

---

## License

Released under the [GPL-3.0](./LICENSE) license.
