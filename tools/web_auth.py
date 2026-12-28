#!/usr/bin/env python3
"""Local email-and-password accounts and firms for the Compute Trade web page."""

from __future__ import annotations

import hashlib
import hmac
import json
import re
import secrets
import sqlite3
import threading
from pathlib import Path

COOKIE = "ct_session"
PBKDF2_ROUNDS = 200_000
SESSION_MAX_AGE = 7 * 24 * 3600
FIRM_PATTERN = re.compile(r"^[\x01-\x7f]{1,8}$")
MAX_FIRMS = 32 * 16


def normalize_email(value: object) -> str:
    if not isinstance(value, str):
        raise ValueError("email is required")
    email = value.strip().lower()
    if not 3 <= len(email) <= 254 or email.count("@") != 1 or " " in email:
        raise ValueError("enter a valid email address")
    local, domain = email.split("@")
    if not local or "." not in domain or domain.startswith(".") or domain.endswith("."):
        raise ValueError("enter a valid email address")
    return email


def normalize_password(value: object) -> str:
    if not isinstance(value, str) or not 8 <= len(value) <= 128:
        raise ValueError("password must be 8 to 128 characters")
    return value


HOUSE_FIRM = "HOUSE"
MAKE_FIRM = "MAKE"
RESERVED_FIRMS = {HOUSE_FIRM, MAKE_FIRM}


def normalize_firm(value: object) -> str:
    if not isinstance(value, str):
        raise ValueError("firm is required")
    firm = value.strip()
    if not FIRM_PATTERN.fullmatch(firm):
        raise ValueError("firm must be one to eight ASCII characters")
    return firm


def hash_password(password: str, salt: bytes) -> bytes:
    return hashlib.pbkdf2_hmac("sha256", password.encode(), salt, PBKDF2_ROUNDS)


def cookie_value(header: str | None, name: str) -> str | None:
    if not header:
        return None
    for part in header.split(";"):
        key, _, value = part.strip().partition("=")
        if key == name:
            return value
    return None


def firms_from_config(path: Path) -> list[str]:
    config = json.loads(path.read_text())
    names: list[str] = []
    for session in config["sessions"]:
        for firm in session["firms"]:
            if firm not in names:
                names.append(firm)
    return names


def write_exchange_config(base_path: Path, firms: list[str], destination: Path) -> None:
    if not firms:
        raise ValueError("at least one firm is required")
    if len(firms) > MAX_FIRMS:
        raise ValueError("firm capacity reached")
    base = json.loads(base_path.read_text())
    sessions = []
    for index in range(0, len(firms), 16):
        sessions.append(
            {
                "logical_access_id": index // 16 + 1,
                "partition_id": 1,
                "firms": firms[index : index + 16],
            }
        )
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_text(
        json.dumps(
            {
                "instruments": base["instruments"],
                "sessions": sessions,
                "limits": base.get("limits", {}),
            },
            indent=2,
        )
        + "\n"
    )


class Accounts:
    def __init__(self, path: Path, seed_firms: list[str]):
        self.path = path
        self.lock = threading.Lock()
        path.parent.mkdir(parents=True, exist_ok=True)
        with self._connect() as db:
            db.execute(
                "CREATE TABLE IF NOT EXISTS firms ("
                "name TEXT PRIMARY KEY, created INTEGER NOT NULL DEFAULT 0)"
            )
            db.execute(
                "CREATE TABLE IF NOT EXISTS users ("
                "email TEXT PRIMARY KEY, salt BLOB NOT NULL, password BLOB NOT NULL, firm TEXT NOT NULL)"
            )
            db.execute(
                "CREATE TABLE IF NOT EXISTS sessions ("
                "token TEXT PRIMARY KEY, email TEXT NOT NULL)"
            )
            for firm in seed_firms:
                db.execute(
                    "INSERT OR IGNORE INTO firms (name, created) VALUES (?, 0)",
                    (normalize_firm(firm),),
                )

    def _connect(self) -> sqlite3.Connection:
        db = sqlite3.connect(self.path)
        db.execute("PRAGMA journal_mode=WAL")
        db.execute("PRAGMA foreign_keys=ON")
        return db

    def firms(self) -> list[str]:
        with self.lock, self._connect() as db:
            rows = db.execute("SELECT name FROM firms ORDER BY created, name").fetchall()
        return [row[0] for row in rows]

    def signup(self, email: object, password: object, firm: object, create_firm: object) -> str:
        email = normalize_email(email)
        password = normalize_password(password)
        firm = normalize_firm(firm)
        if firm in RESERVED_FIRMS:
            raise ValueError("that firm is reserved")
        creating = bool(create_firm)
        salt = secrets.token_bytes(16)
        digest = hash_password(password, salt)
        with self.lock, self._connect() as db:
            existing = db.execute("SELECT 1 FROM firms WHERE name = ?", (firm,)).fetchone()
            if creating:
                if existing is not None:
                    raise ValueError("that firm already exists")
                count = db.execute("SELECT COUNT(*) FROM firms").fetchone()[0]
                if count >= MAX_FIRMS:
                    raise ValueError("firm capacity reached")
                db.execute("INSERT INTO firms (name, created) VALUES (?, 1)", (firm,))
            elif existing is None:
                raise ValueError("choose an existing firm or create a new one")
            try:
                db.execute(
                    "INSERT INTO users (email, salt, password, firm) VALUES (?, ?, ?, ?)",
                    (email, salt, digest, firm),
                )
            except sqlite3.IntegrityError as error:
                db.rollback()
                raise ValueError("that email is already registered") from error
        return self._open_session(email)

    def login(self, email: object, password: object) -> str:
        email = normalize_email(email)
        password = normalize_password(password)
        with self.lock, self._connect() as db:
            row = db.execute(
                "SELECT salt, password FROM users WHERE email = ?", (email,)
            ).fetchone()
        if row is None or not hmac.compare_digest(hash_password(password, row[0]), row[1]):
            raise ValueError("invalid email or password")
        return self._open_session(email)

    def logout(self, token: str | None) -> None:
        if not token:
            return
        with self.lock, self._connect() as db:
            db.execute("DELETE FROM sessions WHERE token = ?", (token,))

    def user_for(self, token: str | None) -> dict | None:
        if not token:
            return None
        with self.lock, self._connect() as db:
            row = db.execute(
                "SELECT users.email, users.firm FROM sessions "
                "JOIN users ON users.email = sessions.email WHERE sessions.token = ?",
                (token,),
            ).fetchone()
        if row is None:
            return None
        return {"email": row[0], "firm": row[1]}

    def _open_session(self, email: str) -> str:
        token = secrets.token_urlsafe(32)
        with self.lock, self._connect() as db:
            db.execute("INSERT INTO sessions (token, email) VALUES (?, ?)", (token, email))
        return token

    def session_cookie(self, token: str) -> str:
        return (
            f"{COOKIE}={token}; HttpOnly; SameSite=Lax; Path=/; Max-Age={SESSION_MAX_AGE}"
        )

    def clear_cookie(self) -> str:
        return f"{COOKIE}=; HttpOnly; SameSite=Lax; Path=/; Max-Age=0"
