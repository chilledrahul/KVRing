import socket

def send(host, port, command):
    with socket.create_connection((host, port), timeout=2) as s:
        s.sendall((command + "\n").encode())
        data = b""
        while not data.endswith(b"\n"):
            chunk = s.recv(4096)
            if not chunk:
                break
            data += chunk
        return data.decode().strip()

assert send("127.0.0.1", 5001, "PING") == "PONG"
assert send("127.0.0.1", 5001, "SET|smoke|works") == "OK"
assert send("127.0.0.1", 5001, "GET|smoke") == "VALUE|works"
assert send("127.0.0.1", 5001, "EXISTS|smoke") == "YES"
assert send("127.0.0.1", 5001, "DELETE|smoke") == "OK"
assert send("127.0.0.1", 5001, "GET|smoke") == "NOT_FOUND"
print("smoke test passed")
