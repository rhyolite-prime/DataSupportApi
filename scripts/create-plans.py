#!/usr/bin/env python3
"""Create the MagmaNet plan catalogue over the admin API.

Reads the request bodies from postman/plans-catalogue.json and POSTs each one to
/api/v1/magma/admin/plans. Standard library only, no dependencies.

    export MAGMA_CLIENT_ID=... MAGMA_CLIENT_SECRET=...
    python3 scripts/create-plans.py --dry-run          # show what would be sent
    python3 scripts/create-plans.py --only GB-1,UNL-7D
    python3 scripts/create-plans.py

Environment:
    MAGMA_API_BASE        default http://127.0.0.1:5702
    MAGMA_CLIENT_ID       required (ClientId header)
    MAGMA_CLIENT_SECRET   required (ClientSecret header)

Re-running is safe: an existing planCode is rejected by the API (unique per
tenant) and reported as a skip. Use PUT /api/v1/magma/admin/plans/{id} to change
a plan that already exists.
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import urllib.error
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_FILE = REPO_ROOT / "postman" / "plans-catalogue.json"


def load_plans(path: Path) -> list[dict]:
    data = json.loads(path.read_text())
    plans = data["plans"] if isinstance(data, dict) else data
    return [p for p in plans if isinstance(p, dict)]


def post_plan(base: str, client_id: str, client_secret: str, plan: dict) -> tuple[int, str]:
    request = urllib.request.Request(
        f"{base.rstrip('/')}/api/v1/magma/admin/plans",
        data=json.dumps(plan).encode(),
        method="POST",
        headers={
            "Content-Type": "application/json",
            "Accept": "application/json",
            "ClientId": client_id,
            "ClientSecret": client_secret,
        },
    )
    try:
        with urllib.request.urlopen(request, timeout=30) as response:
            return response.status, response.read().decode()
    except urllib.error.HTTPError as error:
        return error.code, error.read().decode()
    except urllib.error.URLError as error:
        return 0, str(error.reason)


def message_of(body: str) -> str:
    try:
        return json.loads(body).get("message", "") or ""
    except json.JSONDecodeError:
        return body[:160]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--file", default=str(DEFAULT_FILE), help="catalogue JSON")
    parser.add_argument("--base", default=os.environ.get("MAGMA_API_BASE", "http://127.0.0.1:5702"))
    parser.add_argument("--only", default="", help="comma separated planCodes")
    parser.add_argument("--dry-run", action="store_true", help="print payloads, send nothing")
    args = parser.parse_args()

    plans = load_plans(Path(args.file))
    if args.only:
        wanted = {code.strip() for code in args.only.split(",") if code.strip()}
        plans = [p for p in plans if p.get("planCode") in wanted]

    if args.dry_run:
        print(json.dumps(plans, indent=2))
        return 0

    client_id = os.environ.get("MAGMA_CLIENT_ID", "")
    client_secret = os.environ.get("MAGMA_CLIENT_SECRET", "")
    if not client_id or not client_secret:
        print("MAGMA_CLIENT_ID and MAGMA_CLIENT_SECRET must be set", file=sys.stderr)
        return 2

    created = skipped = failed = 0
    for plan in plans:
        code = plan.get("planCode", "?")
        status, body = post_plan(args.base, client_id, client_secret, plan)
        message = message_of(body)
        if 200 <= status < 300:
            created += 1
            print(f"created  {code:9s} {plan.get('name',''):20s} GHS {plan.get('price')}")
        elif "unique" in message.lower() or "already" in message.lower():
            skipped += 1
            print(f"exists   {code:9s} {message}")
        else:
            failed += 1
            print(f"FAILED   {code:9s} HTTP {status} {message}", file=sys.stderr)

    print(f"\ncreated={created} skipped={skipped} failed={failed}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
