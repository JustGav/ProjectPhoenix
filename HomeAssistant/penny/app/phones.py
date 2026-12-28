"""Tells people things in the Penny app on their phone. phone_route.py is where the phones ask."""

import time

import store

LISTENING = 270  # seconds since a phone last asked, as it asks again within four minutes
SOON = 20  # seconds for a phone to say that it has it


def listening(owner):
    return bool(store.query("SELECT 1 FROM phones WHERE owner=? AND seen>?", owner, time.time() - LISTENING))


def call(owner, words):
    """Say something first. Returns whether a phone has it. If not, it will not come later either."""
    if not listening(owner):
        return False
    store.change("DELETE FROM phone_calls WHERE at<?", time.time() - 2 * 86400)
    number, _ = store.change("INSERT INTO phone_calls (owner,words,at) VALUES (?,?,?)", owner, words, time.time())
    until = time.monotonic() + SOON
    while time.monotonic() < until:
        time.sleep(0.5)
        if store.query("SELECT 1 FROM phone_calls WHERE id=? AND taken IS NOT NULL", number):
            return True
    return not store.change("UPDATE phone_calls SET withdrawn=1 WHERE id=? AND taken IS NULL", number)[1]
