#!/usr/bin/env python3
"""Selectable wake engines: real HTTP daemon, mock adapters, isolated stores."""
import json
import tempfile
from test_provision_first_boot import Device, document, users_line, ADMIN_PASSWORD


def data(device, route="/api/v1/wake-word"):
    status, body = device.request(route)
    assert status == 200, (status, body)
    return json.loads(body)["data"]


def put(device, value, expected=200):
    status, body = device.request("/api/v1/wake-word", "PUT", device.csrf(), value)
    assert status == expected, (value, status, body)
    return json.loads(body)


def main():
    with tempfile.TemporaryDirectory(prefix="wake-choice-") as root:
        with Device(root, "legacy") as d:
            saved = d.config_json()
            saved.pop("wake_engine", None)
            saved["wake_word"] = "Alexa"
            saved["wake_sensitivity"] = 67
            d.config.write_text(json.dumps(saved))
            d.start(users_file=False)
            assert data(d)["wake_engine"] == "executorch"
            assert data(d)["executorch_sensitivity"] == 67
            put(d, {"wake_engine": "microwakeword", "sensitivity": 31})
            state = data(d)
            assert state["wake_engine"] == "microwakeword"
            assert state["microwakeword_sensitivity"] == 31
            assert state["active_wake_engine"] == "microwakeword"
            assert state["engine_fallback"] is False
            assert state["executorch_sensitivity"] == 67
            put(d, {"wake_engine": "executorch"})
            assert data(d)["sensitivity"] == 67
            put(d, {"wake_engine": "microwakeword"})
            assert data(d)["sensitivity"] == 31
            assert data(d, "/api/v1/setup/current")["wake_engine"] == "microwakeword"
            before = d.config.read_bytes()
            for bad in ({"wake_engine": ""}, {"wake_engine": "onnx"},
                        {"wake_engine": None}, {"wake_engine": 1},
                        {"wake_engine": "x" * 64}, {"sensitivity": -1},
                        {"sensitivity": 101}, {"sensitivity": "50"},
                        {"sensitivity": 50.5}, {"sensitivity": True},
                        {"wake_engine": "executorch", "sensitivity": -1},
                        {"wake_word": "Computer"}):
                put(d, bad, 400)
                assert d.config.read_bytes() == before
                assert data(d)["wake_engine"] == "microwakeword"
            models = data(d, "/api/v1/wake-word/models")
            assert models["wake_engine"] == "microwakeword"
            assert models["stock"]["name"] == "alexa"
            status, _ = d.request("/api/v1/wake-word/model", "PUT", d.csrf(), {"model": "custom-executorch"})
            assert status == 400
            d.stop()
            d.start(users_file=False)
            state = data(d)
            assert state["wake_engine"] == "microwakeword"
            assert state["microwakeword_sensitivity"] == 31
            assert state["active_wake_engine"] == "microwakeword"
            assert state["engine_fallback"] is False
            assert state["executorch_sensitivity"] == 67
            put(d, {"wake_engine": "executorch"})
            assert data(d)["sensitivity"] == 67
        with Device(root, "setup") as d:
            d.start(users_file=False)
            assert data(d, "/api/v1/setup/current")["wake_engine"] == "microwakeword"
            assert data(d)["wake_engine"] == "microwakeword"
            assert data(d)["sensitivity"] == 50
            initial = data(d)["executorch_sensitivity"]
            payload = {"hostname":"wake-fixture","ssid":"fixture","security":"open","password":"","volume":35,"wake_word":"Alexa","wake_engine":"microwakeword","wake_sensitivity":43,"local_only":True,"diagnostic_telemetry":False}
            bad = dict(payload, wake_engine="unsupported")
            status, _ = d.request("/api/v1/setup", "POST", d.csrf(), bad)
            assert status == 400
            status, body = d.request("/api/v1/setup", "POST", d.csrf(), payload)
            assert status == 200, (status, body)
            saved = d.config_json()
            assert saved["wake_engine"] == "microwakeword"
            assert saved["wake_sensitivity"] == 43
            assert saved["executorch_sensitivity"] == initial
            assert data(d, "/api/v1/setup/current")["wake_sensitivity"] == 43
        with Device(root, "provision") as d:
            d.deliver(document(admin={"users_line": users_line("wakeowner", ADMIN_PASSWORD)}, settings={"wake_engine": "microwakeword", "wake_word": "Alexa", "wake_sensitivity": 24}))
            d.start(users_file=False)
            d.wait_result()
            saved = d.config_json()
            assert saved["wake_engine"] == "microwakeword", d.result_fields()
            assert saved["wake_sensitivity"] == 24
            assert saved["executorch_sensitivity"] == 50
        # Omitted fields preserve fresh defaults AND existing engine-specific values.
        for label, engine, settings, expected in (
            ("default-provision", "microwakeword", {"volume": 27}, 50),
            ("implicit-sensitivity", "microwakeword", {"wake_sensitivity": 39}, 39),
            ("legacy-provision", "executorch", {"volume": 27}, 73),
        ):
            with Device(root, label) as d:
                saved = d.config_json()
                if engine == "executorch":
                    saved.pop("wake_engine", None)
                    saved["wake_sensitivity"] = 73
                    d.config.write_text(json.dumps(saved))
                d.deliver(document(admin={"users_line": users_line("wakeowner", ADMIN_PASSWORD)}, settings=settings))
                d.start(users_file=False)
                d.wait_result()
                saved = d.config_json()
                assert saved["wake_engine"] == engine, (label, saved)
                assert saved["wake_sensitivity"] == expected, (label, saved)
        with Device(root, "external-engine-change") as d:
            d.start(users_file=False)
            saved = d.config_json()
            saved["wake_engine"] = "executorch"
            saved["wake_sensitivity"] = 64
            d.config.write_text(json.dumps(saved))
            # Model routing refreshes persisted HA intent even without a wake GET.
            assert "wake_engine" not in data(d, "/api/v1/wake-word/models")
            saved["wake_engine"] = "microwakeword"
            d.config.write_text(json.dumps(saved))
            assert data(d, "/api/v1/wake-word/models")["wake_engine"] == "microwakeword"
        with Device(root, "bad-provision") as d:
            before = d.config.read_bytes()
            d.deliver(document(admin={"users_line": users_line("wakeowner", ADMIN_PASSWORD)}, settings={"wake_engine": "unknown"}))
            d.start(users_file=False)
            d.wait_result()
            assert d.config.read_bytes() == before
    print("wake choice: API validation, independent sensitivity, persistence, model isolation and provisioning: ok")


if __name__ == "__main__":
    main()
