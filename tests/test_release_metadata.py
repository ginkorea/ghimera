"""Published identity and the README example are part of the release contract."""

import re
import subprocess
import sys
import tomllib
from pathlib import Path
from shutil import copyfile


def test_release_identity_license_and_readme_are_declared():
    root = Path(__file__).resolve().parents[1]
    project = tomllib.loads((root / "pyproject.toml").read_text())["project"]
    assert project["name"] == "ghimera"
    assert project["version"] == "1.0.0rc1"
    packages = tomllib.loads((root / "uv.lock").read_text())["package"]
    (locked,) = [p for p in packages if p["name"] == project["name"]]
    assert locked["version"] == project["version"]
    assert project["readme"] == "README.md"
    assert f"**Release {project['version']}.**" in (root / project["readme"]).read_text()
    assert project["license"] == "MIT"
    assert project["license-files"] == ["LICENSE"]
    assert "Permission is hereby granted" in (root / "LICENSE").read_text()
    assert project["urls"]["Repository"] == "https://github.com/ginkorea/ghimera"
    assert project["scripts"]["ghimera"] == "ghimera.command:main"
    assert project["scripts"]["ghimera-watch"] == "ghimera.watch_command:main"
    assert {"cssselect", "lxml"} <= {dep["name"] for dep in locked["dependencies"]}


def test_legacy_root_api_refers_to_the_same_implementation():
    import chimera
    import ghimera

    assert chimera.Collector is ghimera.Collector
    assert chimera.ChimeraConfig is ghimera.GhimeraConfig


def test_specialist_entrypoints_import_without_the_research_stack():
    subprocess.run(
        [
            sys.executable,
            "-c",
            """
import sys

import ghimera
from ghimera import native_worker
from ghimera.browser_worker import BrowserRequest

assert "Collector" in dir(ghimera)
assert "hello" in native_worker.OPS
assert BrowserRequest.__module__ == "ghimera.browser_types"
assert not {"ghimera.collector", "ghimera.config", "ghimera.models"} & sys.modules.keys()

from ghimera import Collector
from ghimera.collector import Collector as Implementation
assert Collector is Implementation
""",
        ],
        check=True,
    )


def test_renamed_package_reads_the_existing_config_schema():
    from ghimera import GhimeraConfig

    root = Path(__file__).resolve().parents[1]
    config = GhimeraConfig.from_toml(root / "examples" / "chimera.toml")
    assert config.model_dump(by_alias=True)["schema"] == "chimera.config/1"


def test_readme_offline_recipe_check_runs_against_the_public_api(monkeypatch, capsys, tmp_path):
    root = Path(__file__).resolve().parents[1]
    copyfile(root / "examples" / "collector.toml", tmp_path / "collector.toml")
    monkeypatch.chdir(tmp_path)
    readme = (root / "README.md").read_text()
    # The intent example requires real services. Execute the explicitly offline
    # example instead; concrete Collector adapter behavior is tested separately.
    offline = readme.split("### Check a recipe offline\n", 1)[1]
    code = offline.split("```python\n", 1)[1].split("```", 1)[0]
    namespace: dict[str, object] = {"__name__": "__readme_example__"}
    exec(compile(code, str(root / "README.md"), "exec"), namespace)
    assert capsys.readouterr().out.strip() == "chimera.config/1"
    assert namespace["config"].models is not None


def test_readme_is_standalone_user_documentation():
    readme = (Path(__file__).resolve().parents[1] / "README.md").read_text().casefold()
    # Nothing of one installation: no home folders, private addresses or access tokens.
    assert not re.search(
        r"/home/|/users/|\b10\.\d+\.\d+\.\d+|\b192\.168\.|\.internal\b|_token\b", readme
    )
