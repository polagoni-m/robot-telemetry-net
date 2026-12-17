import os
import shutil
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import vlanlab  # noqa: E402


def pytest_collection_modifyitems(config, items):
    if vlanlab.in_lab():
        return
    skip = pytest.mark.skip(reason="needs the lab namespace: run scripts/vlan_lab.sh test")
    for item in items:
        item.add_marker(skip)


@pytest.fixture
def lab(tmp_path):
    """A freshly built two-switch topology, torn down after the test."""
    vlanlab.up()
    try:
        yield tmp_path
    finally:
        vlanlab.down()


def tool(name: str) -> str | None:
    for d in [os.environ.get("RTN_BUILD", ""), "build-release", "build"]:
        if not d:
            continue
        p = Path(d) if Path(d).is_absolute() else vlanlab.ROOT / d
        exe = p / "tools" / name
        if exe.exists():
            return str(exe)
    return shutil.which(name)


@pytest.fixture
def tools():
    names = ["telemetry_server", "telemetry_client", "rtn_loadgen"]
    found = {n: tool(n) for n in names}
    if not all(found.values()):
        pytest.skip("build the tools first (cmake --build build-release)")
    return found
