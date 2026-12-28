"""Protect the reader redesign when a new source implementation is proposed."""

import runpy

import pytest

check_sources = runpy.run_path("scripts/capabilities.py")["check_reader_sources"]


@pytest.mark.parametrize(
    ("file", "dispatch"),
    [
        ("extra.cpp", 'if (spec.record_source == "office") return read();'),
        ("control.cpp", 'if ("office" != p->spec.record_source) return read();'),
        ("main.cpp", "if (name != (*held).record_source) return read();"),
        ("policy.hpp", 'if (source == "web_news") return read();'),
        ("runner.cpp", "if (id == compat::records::channel) return read();"),
        ("reader.cpp", "auto label = compat::records::video;"),
        ("helper.hpp", "using namespace compat::records;"),
        ("helper.cc", "using namespace compat :: records;"),
        ("reader.inc", "if (spec.record_source.compare(label)) return;"),
        ("collector.cpp", "class NaverReader {};"),
        ("parser.cpp", 'lookup("twitter:title")'),
        ("binding.py", 'host = "vertexaisearch.cloud.google.com"'),
        ("watch.py", 'if "other" == spec.record_source: pass'),
    ],
)
def test_provider_or_output_dispatch_is_refused(tmp_path, file, dispatch):
    directory = tmp_path / ("src/ghimera" if file.endswith(".py") else "native/src")
    directory.mkdir(parents=True)
    (directory / file).write_text(dispatch)
    with pytest.raises(ValueError):
        check_sources(tmp_path)


@pytest.mark.parametrize("directory", ["native/tools", "scripts"])
def test_utilities_keep_legacy_site_names_in_data(tmp_path, directory):
    path = tmp_path / directory
    path.mkdir(parents=True)
    (path / "convert.py").write_text('layout = "naver"')
    with pytest.raises(ValueError, match="names a site"):
        check_sources(tmp_path)


def test_exact_owner_and_registered_rules_remain_available(tmp_path):
    directory = tmp_path / "native/src"
    directory.mkdir(parents=True)
    (directory / "control.cpp").write_text(
        "if (spec.source_id() == SourceId{owner} && spec.output().tracks_articles()) run();"
    )
    check_sources(tmp_path)
