import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


class ChangedClangTidyTest(unittest.TestCase):
    def setUp(self) -> None:
        if not shutil.which("bash") or not shutil.which("git"):
            self.skipTest("bash and git are required")
        temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(temp_dir.cleanup)
        self.root = Path(temp_dir.name)
        self.log = self.root / "clang-tidy.log"
        self.source = self.root / "main.cpp"
        self.source.write_text("int main() { return 0; }\n", encoding="utf-8")
        self.git("init", "--quiet")
        self.commit_source("Base")
        self.base = self.git("rev-parse", "HEAD").strip()
        fake_tidy = self.root / "clang-tidy"
        fake_tidy.write_text(
            '#!/usr/bin/env bash\nprintf "%s\\n" "$@" >> "$CLANG_TIDY_LOG"\n',
            encoding="utf-8",
        )
        fake_tidy.chmod(0o755)
        self.env = os.environ | {
            "PATH": f"{self.root}{os.pathsep}{os.environ['PATH']}",
            "CLANG_TIDY_LOG": str(self.log),
            "CLANG_TIDY_SOURCE_CONFIG_FILE": str(self.root / ".clang-tidy.src"),
        }

    def git(self, *args: str) -> str:
        return subprocess.check_output(
            [
                "git",
                "-c",
                "user.name=Test",
                "-c",
                "user.email=test@example.com",
                "-c",
                "commit.gpgsign=false",
                *args,
            ],
            cwd=self.root,
            text=True,
        )

    def commit_source(self, message: str) -> None:
        self.git("add", "main.cpp")
        self.git("commit", "--quiet", "-m", message)

    def run_lint(self) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["bash", sys.argv[1], self.base, "."],
            cwd=self.root,
            env=self.env,
            check=True,
            capture_output=True,
            text=True,
        )

    def test_dependency_only_change_skips_clang_tidy_without_compile_database(
        self,
    ) -> None:
        version_file = self.root / "GrpcVersion.cmake"
        version_file.write_text("set(A2A_GRPC_VERSION 1.86.0)\n", encoding="utf-8")
        self.git("add", version_file.name)
        self.git("commit", "--quiet", "-m", "Update gRPC")
        self.assertIn("No changed C++ files", self.run_lint().stdout)
        self.assertFalse(self.log.exists())

    def test_compiled_source_change_runs_clang_tidy(self) -> None:
        self.source.write_text("int main() { return 1; }\n", encoding="utf-8")
        self.commit_source("Change source")
        (self.root / ".clang-tidy.src").touch()
        (self.root / "compile_commands.json").write_text(
            json.dumps(
                [{"file": str(self.source)}, {"file": str(self.root / "unchanged.cpp")}]
            ),
            encoding="utf-8",
        )
        self.run_lint()
        self.assertEqual(
            self.log.read_text(encoding="utf-8").splitlines()[3:], [self.source.name]
        )

    def test_compiled_and_optional_sources_keep_changed_file_lint(self) -> None:
        optional = self.root / "optional.cpp"
        optional.touch()
        self.git("add", optional.name)
        self.source.write_text("int main() { return 1; }\n", encoding="utf-8")
        self.commit_source("Change configured and optional sources")
        self.env["CLANG_TIDY_OPTIONAL_SOURCES"] = optional.name
        (self.root / ".clang-tidy.src").touch()
        (self.root / "compile_commands.json").write_text(
            json.dumps([{"directory": str(self.root), "file": self.source.name}]),
            encoding="utf-8",
        )

        result = self.run_lint()

        self.assertIn(
            f"Skipping source outside this build configuration: {optional.name}",
            result.stderr,
        )
        self.assertNotIn("Falling back", result.stderr)
        self.assertEqual(
            self.log.read_text(encoding="utf-8").splitlines()[3:], [self.source.name]
        )

    def test_unexpected_missing_source_still_falls_back(self) -> None:
        self.source.write_text("int main() { return 1; }\n", encoding="utf-8")
        self.commit_source("Change an unrecognized source")
        (self.root / ".clang-tidy.src").touch()
        (self.root / "compile_commands.json").write_text("[]", encoding="utf-8")

        result = self.run_lint()

        self.assertIn(self.source.name, result.stderr)
        self.assertIn("Falling back to full source clang-tidy profile", result.stderr)

    def test_postgres_analyzer_exception_is_scoped_in_both_entrypoints(self) -> None:
        prototype = Path("tests/postgres_async/postgres_session.cpp")
        other_test = Path("tests/postgres_async/postgres_session_test.cpp")
        (self.root / prototype.parent).mkdir(parents=True)
        for path in (prototype, other_test):
            (self.root / path).touch()
        self.git("add", str(prototype), str(other_test))
        self.git("commit", "--quiet", "-m", "Add prototype tests")
        (self.root / ".clang-tidy.tests").touch()
        (self.root / "compile_commands.json").write_text(
            json.dumps([{"file": str(self.root / path)} for path in (prototype, other_test)]),
            encoding="utf-8",
        )

        full_script = Path(sys.argv[1]).with_name("run_clang_tidy.sh")
        invocations = (
            [sys.argv[1], self.base, "."],
            [str(full_script), "--profile", "tests", "."],
        )
        for invocation in invocations:
            with self.subTest(script=invocation[0]):
                self.log.unlink(missing_ok=True)
                subprocess.run(
                    ["bash", *invocation], cwd=self.root, env=self.env, check=True, capture_output=True
                )
                logged = self.log.read_text(encoding="utf-8").splitlines()
                exception = "--checks=-clang-analyzer-core.NullDereference"
                self.assertEqual(logged.count(exception), 1)
                self.assertIn(str(other_test), logged[:logged.index(exception)])
                self.assertEqual(logged[logged.index(exception) + 1:], [str(prototype)])


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
