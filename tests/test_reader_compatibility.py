"""Public imports and recorded names that predate the reader redesign."""

import json
from pathlib import Path

import pytest
from pydantic import SecretStr

from ghimera.ahmia import AhmiaIndexSearch
from ghimera.ahmia_config import AhmiaConfig
from ghimera.ahmia_wire import AhmiaHitEvidence, decode_ahmia
from ghimera.collector import Collector
from ghimera.onion_index import OnionIndexSearch
from ghimera.onion_index_config import OnionIndexConfig
from ghimera.onion_index_wire import IndexHitEvidence, decode_index


def test_native_and_python_agree_on_frozen_service_labels():
    python = json.loads(Path("src/ghimera/compatibility.json").read_bytes())
    native = json.loads(Path("native/compatibility/external.json").read_bytes())
    for name in (
        "grounding_endpoint",
        "grounding_redirect",
        "grounding_key",
        "grounding_tool",
        "card_title",
    ):
        assert native[name] == python[name]


def test_existing_index_imports_resolve_to_the_same_implementation():
    assert AhmiaIndexSearch is OnionIndexSearch
    assert AhmiaConfig is OnionIndexConfig
    assert AhmiaHitEvidence is IndexHitEvidence
    assert decode_ahmia is decode_index
    wire = json.loads(Path("native/compatibility/index.json").read_bytes())
    assert wire["identity"].startswith(OnionIndexSearch.name + "/")
    for model, field in ((OnionIndexConfig, "binding"), (IndexHitEvidence, "observation")):
        assert model.model_json_schema()["properties"]["schema"]["const"] == wire[field]


def test_keyword_aliases_share_the_same_validation_and_never_swap_a_binding(tmp_path):
    path = Path("examples/collector.toml")
    limit = 1_000_000
    first = Collector.from_toml(path, max_config_bytes=limit, ahmia_credential=None)
    second = Collector.from_toml(path, max_config_bytes=limit, index_credential=None)
    assert first.config == second.config
    for key in ("ahmia_credential", "index_credential"):
        with pytest.raises(ValueError, match="require an onion index") as error:
            Collector(first.config, **{key: SecretStr("synthetic-only")})
        assert "synthetic-only" not in str(error.value)
    with pytest.raises(TypeError, match="once"):
        Collector.from_toml(
            tmp_path / "absent.toml",
            max_config_bytes=limit,
            index_credential=None,
            ahmia_credential=None,
        )
    with pytest.raises(TypeError, match="unexpected keyword"):
        Collector(first.config, unknown_credential=None)
