"""OpenRouter for OpenJarvis: an engine for chat, and embeddings for memory."""

import logging
import threading
import time
from collections import OrderedDict

import httpx
import numpy as np
from openjarvis.core.registry import EngineRegistry
from openjarvis.engine._base import EngineConnectionError, messages_to_dicts
from openjarvis.engine._openai_compat import _OpenAICompatibleEngine

import settings
import store

log = logging.getLogger("openrouter")
AGAIN = (408, 429, 500, 502, 503, 504)
PAUSES = (3, 10, 25)  # seconds, when OpenRouter does not say how long to wait
LONGEST_PAUSE = 75  # its limit for free models covers one minute
FREE_PER_MINUTE = 12  # of the 20 that OpenRouter allows, so that chat has room beside learning


class DailyLimit(EngineConnectionError):
    """OpenRouter will take no more requests until tomorrow."""


def _split(url):
    return (url[:-3], "/v1") if url.endswith("/v1") else (url, "")


def _why(response):
    """OpenRouter's own explanation, which never holds the key."""
    try:
        error = response.json()["error"]
        return str(error.get("message") if isinstance(error, dict) else error)[:300]
    except Exception:
        return response.text[:300]


def _pause(response, usual):
    """How long OpenRouter asks to wait before the next try."""
    try:
        more = response.json()["error"]["metadata"]["headers"]
    except Exception:
        more = {}
    said = {k.lower(): v for k, v in [*dict(more).items(), *response.headers.items()]}
    try:
        if "retry-after" in said:
            return max(1.0, float(said["retry-after"]))
        if "x-ratelimit-reset" in said:  # a moment, in thousandths of a second
            return max(1.0, float(said["x-ratelimit-reset"]) / 1000 - time.time() + 1)
    except ValueError:
        pass
    return usual


_turn = threading.Lock()


def _count(kind, model):
    """Count a request. Learning with a free model first waits for room in the minute."""
    if kind != "learning" or not str(model).endswith(":free"):
        return store.called(kind)
    with _turn:
        while store.calls_since(time.time() - 60) >= FREE_PER_MINUTE:
            time.sleep(1)
        store.called(kind)


def _post(client, path, body, kind, pauses=PAUSES):
    """Send a request, trying again when the service is only busy."""
    for usual in (*pauses, None):
        _count(kind, body.get("model"))
        pause = usual
        try:
            response = client.post(path, json=body)
        except (httpx.ConnectError, httpx.ConnectTimeout) as exc:
            if usual is None:
                raise EngineConnectionError("OpenRouter could not be reached") from exc
        except httpx.TimeoutException as exc:
            raise EngineConnectionError("OpenRouter took too long to answer") from exc
        else:
            if response.status_code < 400:
                data = response.json()
                # Some failures arrive with a good status and an error inside.
                if not data.get("error"):
                    return data
                raise EngineConnectionError(f"OpenRouter: {_why(response)}")
            if response.status_code == 429:
                pause = _pause(response, usual)
                if pause and pause > LONGEST_PAUSE:
                    raise DailyLimit(f"OpenRouter's request limit is used up: {_why(response)}")
            if usual is None or response.status_code not in AGAIN:
                raise EngineConnectionError(
                    f"OpenRouter refused (status {response.status_code}): {_why(response)}"
                )
        time.sleep(pause)


class OpenRouterEngine(_OpenAICompatibleEngine):
    engine_id = "openrouter"
    is_cloud = True

    def __init__(self, host=None, *, kind="chat", **_):
        base, self._api_prefix = _split(settings.api_url())
        super().__init__(host or base, api_key=settings.chat_key(), timeout=180.0)
        self._client.headers["X-Title"] = "OpenJarvis"
        self._kind = kind
        self._thoughts = OrderedDict()  # tool call id: reasoning to send back with it

    def _resolve_model_id(self, model):
        return settings.chat_model() if model in ("", None, settings.MODEL) else model

    def _messages(self, messages):
        """Models that reason want their reasoning back beside the tool calls it led to."""
        found = messages_to_dicts(messages)
        for message in found:
            for call in message.get("tool_calls") or []:
                if call.get("id") in self._thoughts:
                    message["reasoning_details"] = self._thoughts[call["id"]]
        return found

    def generate(self, messages, *, model, temperature=0.7, max_tokens=1024, **kwargs):
        name = self._resolve_model_id(model)
        body = {
            "model": name, "messages": self._messages(messages), "temperature": temperature,
            "max_tokens": max_tokens, "stream": False, **kwargs,
        }
        if body.get("tools"):
            body.setdefault("tool_choice", "auto")
        # Unlike the parent class, a refused request is never repeated without its tools:
        # the model would then say that it did something it had no way to do.
        data = _post(self._client, f"{self._api_prefix}/chat/completions", body, self._kind)
        usage = data.get("usage") or {}
        store.spent(self._kind, name, usage.get("cost"))
        choice = (data.get("choices") or [{}])[0]
        if choice.get("error"):
            raise EngineConnectionError(f"OpenRouter: {str(choice['error'])[:300]}")
        message = choice.get("message") or {}
        result = {
            "content": message.get("content") or "",
            "usage": {
                "prompt_tokens": usage.get("prompt_tokens", 0),
                "completion_tokens": usage.get("completion_tokens", 0),
                "total_tokens": usage.get("total_tokens", 0),
            },
            "model": data.get("model", name),
            "finish_reason": choice.get("finish_reason") or "stop",
        }
        calls = message.get("tool_calls") or []
        if calls:
            result["tool_calls"] = [
                {
                    "id": c.get("id") or f"call_{time.time_ns()}_{i}",
                    "name": (c.get("function") or {}).get("name", ""),
                    "arguments": (c.get("function") or {}).get("arguments") or "{}",
                }
                for i, c in enumerate(calls)
            ]
            if message.get("reasoning_details"):
                self._thoughts[result["tool_calls"][0]["id"]] = message["reasoning_details"]
                while len(self._thoughts) > 200:
                    self._thoughts.popitem(last=False)
        return result

    def list_models(self):
        return [settings.MODEL]

    def health(self):
        return bool(settings.chat_key())


_embedder = None
embedding_kind = "embedding"  # practice sets this to learning, so that its limits cover both


def embed(texts):
    """One row for each text, each of length 1, so that a dot product compares them."""
    global _embedder
    if _embedder is None:
        _embedder = httpx.Client(
            timeout=10, headers={"Authorization": f"Bearer {settings.embedding_key()}"}
        )
    model = settings.embedding_model()
    data = _post(
        _embedder, f"{settings.api_url()}/embeddings", {"model": model, "input": list(texts)},
        embedding_kind, pauses=(),  # memory can also search by word, so it never waits long
    )
    store.spent(embedding_kind, model, (data.get("usage") or {}).get("cost"))
    rows = sorted(data["data"], key=lambda d: d.get("index", 0))
    if len(rows) != len(texts):
        raise EngineConnectionError("OpenRouter sent the wrong number of embeddings")
    found = np.array([r["embedding"] for r in rows], dtype=np.float32)
    return found / np.maximum(np.linalg.norm(found, axis=1, keepdims=True), 1e-9)


def register():
    """Make OpenRouter the only engine, so that nothing else is looked for or used."""
    import openjarvis.engine  # noqa: F401  # fills the registry

    EngineRegistry.clear()
    EngineRegistry.register_value("openrouter", OpenRouterEngine)
