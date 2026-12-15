#!/usr/bin/env python3
"""Save a PNG of what OBS shows (the HDMI capture of the PS5) through obs-websocket v5.

usage: python3 tools/webbench/obs_shot.py [out.png]   (default output/screenshots/obs_latest.png)

Same connection rules as obs_record.py (port 4455, OBS_WS_PASSWORD if set).
"""
import base64
import hashlib
import json
import os
import sys
import uuid

import websocket  # websocket-client

URL = os.environ.get("OBS_WS_URL", "ws://127.0.0.1:4455")
PASSWORD = os.environ.get("OBS_WS_PASSWORD", "")
OUT = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "output/screenshots/obs_latest.png")


def auth_string(challenge, salt):
    secret = base64.b64encode(hashlib.sha256((PASSWORD + salt).encode()).digest()).decode()
    return base64.b64encode(hashlib.sha256((secret + challenge).encode()).digest()).decode()


ws = websocket.create_connection(URL, timeout=15)
hello = json.loads(ws.recv())
ident = {"op": 1, "d": {"rpcVersion": 1}}
if "authentication" in hello["d"]:
    a = hello["d"]["authentication"]
    ident["d"]["authentication"] = auth_string(a["challenge"], a["salt"])
ws.send(json.dumps(ident))
json.loads(ws.recv())


def request(kind, data=None):
    rid = str(uuid.uuid4())
    ws.send(json.dumps({"op": 6, "d": {"requestType": kind, "requestId": rid, "requestData": data or {}}}))
    while True:
        msg = json.loads(ws.recv())
        if msg.get("op") == 7 and msg["d"].get("requestId") == rid:
            return msg["d"]


scene = request("GetCurrentProgramScene")["responseData"]["currentProgramSceneName"]
os.makedirs(os.path.dirname(OUT), exist_ok=True)
res = request("SaveSourceScreenshot", {"sourceName": scene, "imageFormat": "png",
                                       "imageFilePath": OUT, "imageWidth": 1280})
if not res["requestStatus"].get("result"):
    sys.exit("screenshot failed: %s" % res["requestStatus"])
print(OUT)
ws.close()
