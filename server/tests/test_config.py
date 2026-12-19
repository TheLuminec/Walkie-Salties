import json

import pytest

from walkie_relay.config import ConfigError, hash_token, load_devices, load_settings, parse_devices
from walkie_relay.devices import main


@pytest.fixture
def path(tmp_path, monkeypatch):
    path = tmp_path / "devices.json"
    monkeypatch.setenv("WALKIE_DEVICES", str(path))
    for name in ("WALKIE_HOST", "WALKIE_PORT", "WALKIE_MAX_TALK_S"):
        monkeypatch.delenv(name, raising=False)
    return path


def entry(**changes):
    return {"id": "salt-1", "name": "Caleb", "channel": "main", "token_sha256": hash_token("x")} | changes


@pytest.mark.parametrize(
    "devices",
    [
        [entry(id="Salt 1")],
        [entry(id=None)],
        [entry(name="")],
        [entry(channel="a b")],
        [entry(token_sha256="secret")],
        [entry(), entry(token_sha256=hash_token("y"))],
        [entry(), entry(id="salt-2")],
        ["salt-1"],
        None,
    ],
)
def test_bad_device_lists_are_refused(devices):
    with pytest.raises(ConfigError):
        parse_devices({"devices": devices})


def test_add_prints_the_token_and_stores_only_its_hash(path, capsys):
    assert main(["add", "salt-1", "--name", "Caleb"]) == 0
    token = capsys.readouterr().out.splitlines()[1]
    assert token not in path.read_text()
    (device,) = load_devices(path)
    assert (device.id, device.name, device.channel) == ("salt-1", "Caleb", "main")
    assert device.token_sha256 == hash_token(token)


def test_duplicate_add_changes_nothing(path):
    assert main(["add", "salt-1"]) == 0
    before = path.read_text()
    assert main(["add", "salt-1"]) == 1
    assert path.read_text() == before


def test_remove(path):
    main(["add", "salt-1"])
    main(["add", "salt-2"])
    assert main(["remove", "salt-1"]) == 0
    assert [d.id for d in load_devices(path)] == ["salt-2"]
    assert main(["remove", "salt-1"]) == 1


def test_settings(path, monkeypatch):
    with pytest.raises(ConfigError, match="can't read"):
        load_settings()
    path.write_text("{")
    with pytest.raises(ConfigError, match="not valid JSON"):
        load_settings()
    path.write_text(json.dumps({"devices": []}))
    assert load_settings().port == 8002
    monkeypatch.setenv("WALKIE_PORT", "lots")
    with pytest.raises(ConfigError):
        load_settings()
