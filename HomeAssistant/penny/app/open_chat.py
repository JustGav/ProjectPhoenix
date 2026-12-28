"""Puts a new chat in somebody's chat page, with a first message from the assistant.

Open WebUI's own Python runs this, with its settings, and its own code does the writing.
"""

import asyncio
import json
import logging
import sys
import time
import uuid

sys.path.insert(0, "/app/backend")


async def add(owner, title, words, model, name):
    from open_webui.internal.db import get_async_db_context
    from open_webui.models.chats import Chat, ChatForm, Chats
    from sqlalchemy import update

    number = str(uuid.uuid4())
    message = {
        "id": number, "parentId": None, "childrenIds": [], "role": "assistant", "content": words,
        "model": model, "modelName": name, "modelIdx": 0, "timestamp": int(time.time()), "done": True,
    }
    chat = await Chats.insert_new_chat(str(uuid.uuid4()), owner, ChatForm(chat={
        "title": title, "models": [model], "params": {}, "files": [], "tags": [],
        "history": {"messages": {number: message}, "currentId": number}, "messages": [message],
    }))
    async with get_async_db_context() as db:  # so that it shows as unread
        await db.execute(update(Chat).where(Chat.id == chat.id).values(last_read_at=0))
        await db.commit()
    return chat.id


if __name__ == "__main__":
    logging.disable(logging.CRITICAL)
    print("CHAT", asyncio.run(add(**json.load(sys.stdin))))
