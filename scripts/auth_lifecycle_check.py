"""End-to-end checks of the token lifecycle against two running servers (A:8080, B:8081)."""
import asyncio, json, sys, time, urllib.request, urllib.error
import websockets

A, B = "http://127.0.0.1:8080", "http://127.0.0.1:8081"
results = []

def call(base, path, body=None, token=None, method="POST"):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(base + path, data=data, method=method)
    req.add_header("content-type", "application/json")
    if token: req.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(req, timeout=5) as r: return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        raw = e.read()
        return e.code, (json.loads(raw) if raw else {})

def check(name, cond, detail=""):
    results.append(cond)
    print(("PASS " if cond else "FAIL ") + name + ("" if cond else f"   <- {detail}"))

def login(base, role, i):
    s, j = call(base, "/v1/auth/dev-token", {"role": role, "id": i}); assert s == 200, j; return j

def get_trip(base, tok):  # 404 = authenticated (trip just doesn't exist); 401 = token rejected
    return call(base, "/v1/trips/999999999", token=tok, method="GET")

async def ws_open(base, path, tok):
    url = base.replace("http", "ws") + f"{path}?token={tok}"
    return await websockets.connect(url)

async def closed_within(ws, seconds):
    try:
        while True:
            await asyncio.wait_for(ws.recv(), timeout=seconds)
    except websockets.ConnectionClosed as e:
        return True, e.rcvd.reason if e.rcvd else ""
    except asyncio.TimeoutError:
        return False, ""

async def main():
    # 1. login gives both tokens; access works on both servers
    t = login(A, "rider", 9001)
    check("dev login returns access + refresh token", t.get("refresh_token") and t.get("access_token") and t["expires_in_s"] == 900, t)
    check("access token accepted on server A", get_trip(A, t["access_token"])[0] == 404)
    check("access token accepted on server B", get_trip(B, t["access_token"])[0] == 404)

    # 2. rotation
    s, t2 = call(A, "/v1/auth/refresh", {"refresh_token": t["refresh_token"]})
    check("refresh returns a NEW pair", s == 200 and t2["refresh_token"] != t["refresh_token"], (s, t2))
    check("new access token works", get_trip(A, t2["access_token"])[0] == 404)

    # 3. reuse detection: the first refresh token comes back
    s, j = call(A, "/v1/auth/refresh", {"refresh_token": t["refresh_token"]})
    check("reusing a used refresh token -> 401 refresh_token_reused", s == 401 and j.get("error") == "refresh_token_reused", (s, j))
    s, j = call(A, "/v1/auth/refresh", {"refresh_token": t2["refresh_token"]})
    check("...and the rest of that session is revoked too", s == 401, (s, j))
    s, j = get_trip(A, t2["access_token"])
    check("...and the user's access tokens are revoked on A", s == 401 and j.get("error") == "token_revoked", (s, j))
    await asyncio.sleep(1.6)
    s, j = get_trip(B, t2["access_token"])
    check("...and on B within ~1 s (Redis sync)", s == 401 and j.get("error") == "token_revoked", (s, j))
    await asyncio.sleep(1.1)
    fresh = login(A, "rider", 9001)
    check("a NEW login afterwards works again", get_trip(A, fresh["access_token"])[0] == 404)

    # 4. logout revokes exactly that token
    other = login(A, "rider", 9001)
    s, _ = call(A, "/v1/auth/logout", {"refresh_token": other["refresh_token"]}, token=other["access_token"])
    check("logout -> 200", s == 200)
    check("logged-out token rejected", get_trip(A, other["access_token"])[1].get("error") == "token_revoked")
    check("logged-out session's refresh token rejected", call(A, "/v1/auth/refresh", {"refresh_token": other["refresh_token"]})[0] == 401)
    check("the user's OTHER session still works", get_trip(A, fresh["access_token"])[0] == 404)
    check("garbage refresh token -> 401 invalid_refresh_token",
          call(A, "/v1/auth/refresh", {"refresh_token": "x" * 43})[1].get("error") == "invalid_refresh_token")

    # 5. admin revokes a driver: their live WebSockets on BOTH servers are closed
    admin = login(A, "admin", 0)["access_token"]
    d = login(A, "driver", 777)["access_token"]
    rider = login(A, "rider", 9002)["access_token"]
    wa = await ws_open(A, "/ws/driver", d)
    wr = await ws_open(B, "/ws/rider", rider)
    await asyncio.wait_for(wa.recv(), 3)  # welcome
    check("non-admin can't revoke", call(A, "/v1/auth/revoke", {"role": "driver", "id": 777}, token=rider)[0] == 403)
    t0 = time.time()
    s, j = call(A, "/v1/auth/revoke", {"role": "driver", "id": 777}, token=admin)
    check("admin revokes driver 777", s == 200, (s, j))
    closed, reason = await closed_within(wa, 3)
    check(f"driver's live WebSocket on A closed ({time.time()-t0:.2f} s)", closed, reason)
    try:
        w2 = await ws_open(A, "/ws/driver", d)
        closed2, _ = await closed_within(w2, 3)
        check("revoked driver can't reconnect", closed2)
    except Exception:
        check("revoked driver can't reconnect", True)
    # rider on B is unaffected
    closed_r, _ = await closed_within(wr, 1.5)
    check("an unrelated rider's WebSocket on B stays open", not closed_r)

    # 6. revoke by jti, observed on B
    tok = login(A, "rider", 9003)["access_token"]
    payload = json.loads(__import__("base64").urlsafe_b64decode(tok.split(".")[1] + "=="))
    call(A, "/v1/auth/revoke", {"jti": payload["jti"], "exp": payload["exp"]}, token=admin)
    await asyncio.sleep(1.6)
    check("revoke by jti on A -> rejected on B", get_trip(B, tok)[1].get("error") == "token_revoked")
    s, j = call(A, "/v1/stats", method="GET")
    print(f"\n{sum(results)}/{len(results)} passed")
    sys.exit(0 if all(results) else 1)

asyncio.run(main())
