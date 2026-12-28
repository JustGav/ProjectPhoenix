"""OpenJarvis' memory, kept in the app's database and searched with OpenRouter embeddings."""

import logging
import re
import threading
import time

import numpy as np
from openjarvis.core.registry import MemoryRegistry
from openjarvis.tools.storage._stubs import MemoryBackend, RetrievalResult

import settings
import store
import openrouter
from person import asking

log = logging.getLogger("memory")


REST = 300  # seconds without trying embeddings again after they failed
_resting_until = 0


class Resting(RuntimeError):
    pass


def embed(texts):
    """Embed, unless it failed a moment ago: a broken service must not slow every chat."""
    global _resting_until
    if time.monotonic() < _resting_until:
        raise Resting
    try:
        return openrouter.embed(texts)
    except Exception as exc:
        _resting_until = time.monotonic() + REST
        log.warning("Embeddings failed, so memory is searched by word for a while: %s", exc)
        raise Resting from exc


def _words(text):
    return set(re.findall(r"\w+", text.lower()))


class HomeMemory(MemoryBackend):
    """Memories of the whole home, and of each person. An empty owner means everyone's.

    Whatever searches here sees the shared ones and those of the person asking, never those
    of anyone else.
    """

    backend_id = "openrouter"

    def __init__(self, db_path=None):
        store.prepare()

    def store(self, content, *, source="", metadata=None, embed_now=True, owner=""):
        content = " ".join(content.split())
        if not content:
            raise ValueError("There is nothing to remember")
        store.change(
            "INSERT OR IGNORE INTO memories (text,source,created,owner) VALUES (?,?,?,?)",
            content, source or "", time.time(), owner,
        )
        if embed_now:
            self._embed_missing()
        return str(store.query(
            "SELECT id FROM memories WHERE text=? AND owner=?", content, owner
        )[0]["id"])

    @staticmethod
    def known(content, owner=""):
        """The number of the same fact, if it is kept already."""
        rows = store.query(
            "SELECT id FROM memories WHERE text=? AND owner=?", " ".join(content.split()), owner,
        )
        return rows[0]["id"] if rows else None

    def _embed_missing(self):
        """Embed what is new, and everything again after the embedding model has changed."""
        model = settings.embedding_model()
        missing = store.query(
            "SELECT id,text FROM memories WHERE vector IS NULL OR model IS NOT ?", model
        )
        try:
            for start in range(0, len(missing), 64):
                part = missing[start:start + 64]
                for row, vector in zip(part, embed([r["text"] for r in part])):
                    store.change(
                        "UPDATE memories SET vector=?, model=? WHERE id=?",
                        vector.tobytes(), model, row["id"],
                    )
        except Resting:
            pass  # they are embedded at a later search

    def ranked(self, query):
        """What the person asking may see, with how well each fits, best first."""
        mine = asking.get().id
        if not store.query("SELECT 1 FROM memories WHERE owner IN ('',?) LIMIT 1", mine):
            return []
        self._embed_missing()
        rows = store.query("SELECT * FROM memories WHERE owner IN ('',?)", mine)
        model, wanted, asked = settings.embedding_model(), None, _words(query)
        try:
            wanted = embed([query])[0]
        except Resting:
            pass
        for row in rows:
            vector = row["vector"] if row["model"] == model else None
            if wanted is not None and vector:
                row["score"] = float(np.dot(wanted, np.frombuffer(vector, dtype=np.float32)))
            else:
                row["score"] = len(asked & _words(row["text"])) / max(len(asked), 1)
        return sorted(rows, key=lambda r: -r["score"])

    def retrieve(self, query, *, top_k=5, **_):
        name = asking.get().name
        return [
            RetrievalResult(
                content=r["text"], score=r["score"],
                source=f"only about {name}" if r["owner"] else "shared by everyone",
                metadata={"id": r["id"], "personal": bool(r["owner"])},
            )
            for r in self.ranked(query)[:top_k]
        ]

    def delete(self, doc_id):
        return store.change("DELETE FROM memories WHERE id=?", int(doc_id))[1] > 0

    def forget(self, number):
        """Delete a memory, if the person asking may see it."""
        return store.change(
            "DELETE FROM memories WHERE id=? AND owner IN ('',?)", int(number), asking.get().id
        )[1] > 0

    def clear(self):
        store.change("DELETE FROM memories")


def register():
    MemoryRegistry.register_value("openrouter", HomeMemory)


def add_starting_memories():
    """Learn each memory in the options once, so that a deleted one stays deleted."""
    memory = HomeMemory()
    for text in settings.get("starting_memories", []):
        text = " ".join(str(text).split())
        if text and not store.query("SELECT 1 FROM seeded WHERE text=?", text):
            memory.store(text, source="options", embed_now=False)
            store.change("INSERT INTO seeded VALUES (?)", text)
    threading.Thread(target=memory._embed_missing, daemon=True).start()
