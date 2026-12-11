"""Bundle the independent native libraries in a platform-tagged wheel."""

import subprocess
import sys
from pathlib import Path

from setuptools import Distribution, setup
from setuptools.command.bdist_wheel import bdist_wheel
from setuptools.command.build_py import build_py

ROOT = Path(__file__).resolve().parent
LIBRARY = "libpgwhatif.dylib" if sys.platform == "darwin" else "libpgwhatif.so"


class BuildEngines(build_py):
    def run(self):
        import json
        import runpy

        manifest = runpy.run_path(str(ROOT / "tools/provenance.py"))["native_manifest"]

        for release in json.loads((ROOT / "pgwhatif/versions.json").read_text()):
            major = release.split(".")[0]
            directory = ROOT / "pgwhatif/engines" / major
            stamp = directory / "manifest.json"
            if (
                not stamp.is_file()
                or json.loads(stamp.read_text()) != manifest(release)
                or not (directory / LIBRARY).is_file()
                or not (directory / "settings.json").is_file()
            ):
                subprocess.run(
                    [sys.executable, "tools/build.py", "native", "--version", major],
                    cwd=ROOT,
                    check=True,
                )
        super().run()


class EngineDistribution(Distribution):
    def has_ext_modules(self):
        return True


class PlatformWheel(bdist_wheel):
    def finalize_options(self):
        super().finalize_options()
        self.root_is_pure = False

    def get_tag(self):
        _, _, platform = super().get_tag()
        return "py3", "none", platform


setup(
    package_data={
        "pgwhatif": [
            "py.typed",
            "versions.json",
            f"engines/*/{LIBRARY}",
            "engines/*/LICENSE.md",
            "engines/*/POSTGRES-LICENSE",
            "engines/*/manifest.json",
            "engines/*/settings.json",
        ]
    },
    distclass=EngineDistribution,
    cmdclass={"build_py": BuildEngines, "bdist_wheel": PlatformWheel},
)
