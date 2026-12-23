"""Read-only HTTP and NUT capture. Run with the IP and the NUT name."""
import concurrent.futures
import datetime
import json
import pathlib
import socket
import sys
import time
import urllib.request


def fetch(path):
    with urllib.request.urlopen(f"http://{address}/api/{path}", timeout=1.5) as response:
        return json.load(response)


def nut():
    with socket.create_connection((address, 3493), timeout=1.5) as client:
        client.sendall(f"GET VAR {name} ups.status\n".encode())
        with client.makefile("rb") as stream:
            return stream.readline(256).decode().strip()


def compare(raw, web, last):
    """Compare new APC status events with the nearest polled snapshot."""
    events = []
    for event in raw.get("inputs", []):
        if event["seq"] <= last:
            continue
        data = bytes.fromhex(event["hex"])
        if len(data) < 2:
            continue
        fields = {}
        if data[0] == 22:
            fields = {"ac": (data[1] >> 2) & 1, "discharging": (data[1] >> 1) & 1,
                      "internal_comm_lost": data[1] >> 7}
        elif data[0] == 19:
            fields = {"ac": data[1]}
        elif data[0] == 6 and len(data) >= 3:
            fields = {"discharging": data[2]}
        feature = raw.get("reports", {}).get(f"F{data[0]}", {})
        events.append(dict(seq=event["seq"], id=data[0], fields=fields,
                           feature=feature.get("hex"), interrupt=event["hex"],
                           web=web.get("ups_status")))
    return events


def read(fn):
    try:
        return fn()
    except Exception as error:
        return {"error": str(error)}


if __name__ == "__main__":
    address, name, directory, seconds = sys.argv[1:]
    path = pathlib.Path(directory) / time.strftime("hid-%Y%m%d-%H%M%S.jsonl")
    print(path, flush=True)
    previous = None
    last = 0
    with path.open("x", encoding="utf-8") as log, concurrent.futures.ThreadPoolExecutor(2) as pool:
        end = time.monotonic() + int(seconds)
        while time.monotonic() < end:
            start = time.monotonic()
            stamp = datetime.datetime.now().astimezone().isoformat(timespec="milliseconds")
            result = pool.submit(read, nut)
            raw = read(lambda: fetch("hid/raw"))
            web = read(lambda: fetch("status"))
            status = result.result()
            count = raw.get("input_count", last)
            if count < last:
                last = 0
            events = compare(raw, web, last)
            missed = max(0, count - last - len(raw.get("inputs", [])))
            last = count
            suspect = raw.get("unchanged_ms", 0) >= 30000 and web.get("internal_comm_lost") == 1
            print(json.dumps(dict(time=stamp, raw=raw, web=web, nut=status,
                                  comparison=events, missed=missed,
                                  check_freshness=suspect)), file=log, flush=True)
            key = web.get("ups_status"), status, web.get("reset_reason"), web.get("data_valid")
            if key != previous:
                print(stamp, key, raw.get("ms"), flush=True)
                previous = key
            time.sleep(max(0, 0.8 - (time.monotonic() - start)))
