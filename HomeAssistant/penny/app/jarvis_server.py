"""Starts OpenJarvis' own server with OpenRouter, the home's memory and the home's agent."""

import json
import logging

import person
import pictures
import settings


class ForTheAgent:
    """Tidies chat requests so that each one reaches the agent.

    OpenJarvis hands a request that brings its own tools straight to the model, which would
    skip the agent, its memory and its rules. It also only takes messages of plain text.
    """

    DROP = ("tools", "tool_choice", "functions", "function_call", "response_format")

    def __init__(self, app):
        self.app = app

    async def __call__(self, scope, receive, send):
        if scope["type"] == "http" and (scope["method"], scope["path"]) == ("GET", "/v1/models"):
            return await self.models(scope, receive, send)
        if scope["type"] != "http" or scope["path"] != "/v1/chat/completions":
            return await self.app(scope, receive, send)
        person.asking.set(person.from_headers(scope["headers"]))
        body, more = b"", True
        while more:
            part = await receive()
            if part["type"] == "http.disconnect":
                return
            body, more = body + part.get("body", b""), part.get("more_body", False)
        try:
            body = json.dumps(self.tidy(json.loads(body))).encode()
        except (ValueError, AttributeError, TypeError):
            pass  # OpenJarvis explains what is wrong with it
        headers = [(k, v) for k, v in scope["headers"] if k.lower() != b"content-length"]
        scope = {**scope, "headers": [*headers, (b"content-length", str(len(body)).encode())]}
        waiting = [{"type": "http.request", "body": body, "more_body": False}]

        async def again():
            return waiting.pop() if waiting else await receive()

        await self.app(scope, again, send)

    async def models(self, scope, receive, send):
        """The only model there is, with the name people see."""
        from starlette.responses import JSONResponse

        only = {"id": settings.MODEL, "object": "model", "name": settings.name(),
                "owned_by": "openjarvis"}
        await JSONResponse({"object": "list", "data": [only]})(scope, receive, send)

    def tidy(self, request):
        for name in self.DROP:
            request.pop(name, None)
        request["model"] = settings.MODEL
        kept = []
        for message in request.get("messages", []):
            if message.get("role") not in ("system", "user", "assistant"):
                continue
            words = message.get("content")
            if isinstance(words, list):
                words = "\n".join(p.get("text", "") for p in words if p.get("type") == "text")
            if words and message["role"] == "assistant":
                words = pictures.without(words)
            if words:
                kept.append({"role": message["role"], "content": words})
        request["messages"] = kept
        return request


def main():
    logging.basicConfig(level=logging.INFO, format="[jarvis] %(levelname)s %(name)s: %(message)s")
    logging.getLogger("httpx").setLevel(logging.WARNING)

    import openjarvis.agents  # noqa: F401
    import openjarvis.server.app as server
    import openjarvis.tools  # noqa: F401
    from openjarvis.cli.serve import serve

    import calendar_tools  # noqa: F401
    import task_tools  # noqa: F401
    import alert_tools  # noqa: F401
    import gaps  # noqa: F401
    import rooms  # noqa: F401
    import weather  # noqa: F401
    import routines  # noqa: F401
    import leaving  # noqa: F401
    import home_agent  # noqa: F401
    import memory_backend
    import openrouter
    import speech
    import tools  # noqa: F401

    person.follow_into_tools()
    openrouter.register()
    memory_backend.register()
    memory_backend.add_starting_memories()

    make = server.create_app

    def create_app(*args, **kwargs):
        app = make(*args, **kwargs)
        app.add_middleware(ForTheAgent)
        app.add_middleware(speech.ForTheChat)
        return app

    server.create_app = create_app
    serve.main(args=[], standalone_mode=False)


if __name__ == "__main__":
    main()
