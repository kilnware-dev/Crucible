"""A native CBI must share source-provider identity, not clone its declarations."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[4]


def run(root, *args):
    return subprocess.run([str(compiler), "--batch", *args], cwd=root,
                          capture_output=True, text=True, timeout=90)


def output(result):
    return result.stdout + result.stderr


with tempfile.TemporaryDirectory(prefix="crucible-source-provider-cbi-") as directory:
    root = pathlib.Path(directory)
    providers = root / "providers"
    (providers / "std").mkdir(parents=True)
    shutil.copyfile(repo / "libs/std/source_location.cb", providers / "std/source_location.cb")
    (providers / "std/main.cb").write_text('include "source_location.cb";\n'
        'module std { module source_location { import "source_location.cb"; } }\n')
    shutil.copytree(repo / "libs/test", providers / "test")
    (providers / "record").mkdir()
    record = providers / "record/main.cb"
    first_record = '''module record {
    class Entry {
      public:
        i32 value;
        fn Entry(i32 value) : this.value = value {}
    }
}
'''
    record.write_text(first_record)
    manifest = '''version: "2026.12"
defaults:
  profile: checks
profiles:
  checks:
    optimization: O0
    tests: true
    proofs: false
  proofs:
    optimization: O0
    tests: true
    proofs: true
  release:
    optimization: O2
    tests: false
    proofs: false
providers:
  - type: directory
    path: providers
targets:
  producer:
    type: static
    entry: producer.cb
  app:
    type: executable
    entry: app.cb
  proof_app:
    type: executable
    entry: proof_app.cb
'''
    (root / "cinnabar.yaml").write_text(manifest)
    (root / "producer.cb").write_text('''include <test>;
include <record>;
include "api.cb";
import <test>;
module producer { import "api.cb"; }
meta if (concept { typename std::build::Tests; }) {
    #[ "test" ] fn producer_test() ! assert_failure { assert(true); }
}
''')
    (root / "api.cb").write_text("""import <record>;
export fn get() -> i32 { return 7; }
export fn read(Entry& object) -> i32 { return object.value; }
""")
    (root / "app.cb").write_text('''include <producer>;
include <test>;
include <record>;
import <producer>;
import <test>;
import <record>;
meta if (concept { typename std::build::Tests; }) {
    #[ "test" ] fn app_test() ! assert_failure {
        Entry item = Entry(7);
        assert(get() == item.value);
        assert(read(item) == 7);
    }
}
fn main(i32 argc, char** argv) -> i32 { return get() - 7; }
''')
    (root / "proof_app.cb").write_text('''include <producer>;
include <test>;
import <test>;
meta if (concept { typename std::build::Tests; }) {
    #[ "test" ] fn actual_proof_test() ! assert_failure { assert(true); }
}
fn main(i32 argc, char** argv) -> i32 { return 0; }
''')
    built = run(root, "test", "cinnabar.yaml", "app")
    assert built.returncode == 0 and "PASS app_test" in built.stdout, output(built)
    assert "PASS producer_test" not in built.stdout, output(built)
    producer_cbi = root / ".build/checks/producer.cbi"
    descriptor = producer_cbi.read_bytes()
    assert b"SOURCE-PROVIDER-1" in descriptor and b'__crucible_test_report_failure_v1' not in descriptor, descriptor
    assert b'"test"' in descriptor and b'"std"' in descriptor and b'"record"' in descriptor, descriptor
    print("PASS two native targets import the same source providers without cloning declarations or reporter bindings")

    # The producer's private module dependencies must be available to its
    # source interface even when the consumer does not directly include them.
    (root / "transitive.cb").write_text('''include <producer>; import <producer>;
fn main(i32 argc, char** argv) -> i32 { return get() - 7; }
''')
    (root / "cinnabar.yaml").write_text(manifest + '''  transitive:
    type: executable
    entry: transitive.cb
''')
    result = run(root, "build", "cinnabar.yaml", "transitive")
    assert result.returncode == 0 and "Build succeeded" in result.stdout, output(result)
    print("PASS native CBI resolves transitive directory providers")

    (root / "cinnabar.yaml").write_text(manifest.replace("profile: checks", "profile: proofs"))
    result = run(root, "test", "cinnabar.yaml", "proof_app")
    assert result.returncode == 0 and "PASS actual_proof_test" in result.stdout, output(result)
    print("PASS proof-enabled native producer and consumer execute actual canonical assertions")
    # Prove that provider-private export projection does not close an actual
    # executable path that reports assertions outside a test.
    proof_source = root / "proof_app.cb"
    previous = proof_source.read_text()
    proof_source.write_text(previous.replace("return 0;", "assert(false) ?? { case assert_failure: yield; }; return 0;"))
    result = run(root, "build", "cinnabar.yaml", "proof_app")
    assert "CAT1010" in output(result) and "active verified test execution context" in output(result), output(result)
    proof_source.write_text(previous)
    print("PASS proof still rejects active reporter calls outside test execution")

    (root / "cinnabar.yaml").write_text(manifest.replace("profile: checks", "profile: release"))
    result = run(root, "build", "cinnabar.yaml", "app")
    assert result.returncode == 0 and "Build succeeded" in result.stdout, output(result)
    executable = root / ".build/release" / ("app.exe" if os.name == "nt" else "app")
    ordinary = subprocess.run([str(executable)], cwd=root, env={**os.environ, "CRUCIBLE_CHECK": "1"},
                              capture_output=True, text=True, timeout=10)
    assert ordinary.returncode == 0 and "PASS " not in ordinary.stdout, ordinary.stdout
    print("PASS release native producer and consumer exclude their tests")

    # Consume the actual previously published native descriptor externally,
    # with no project producer target to silently rebuild it.
    published = root / "published"
    published.mkdir()
    for artifact in (root / ".build/checks").glob("producer.*"):
        shutil.copyfile(artifact, published / artifact.name)
    external = manifest.replace('  producer:\n    type: static\n    entry: producer.cb\n', '')
    external = external.replace("  - type: directory\n    path: providers",
                                "  - type: directory\n    path: published\n  - type: directory\n    path: providers")
    (root / "cinnabar.yaml").write_text(external)
    result = run(root, "build", "cinnabar.yaml", "app")
    assert "Build succeeded" in result.stdout, output(result)

    # The provider source can have an ordinary requires declaration whose
    # selection depends on the target types without changing source text.
    # A test-enabled native producer and a release consumer are not paired by
    # identical source bytes alone.
    (root / "cinnabar.yaml").write_text(external.replace("profile: checks", "profile: release"))
    result = run(root, "build", "cinnabar.yaml", "app")
    assert "Build failed" in output(result) and "source provider snapshot does not match native library: producer requires" in output(result), output(result)
    (root / "cinnabar.yaml").write_text(external)
    print("PASS external CBI fails closed when provider target type environment changes")

    # Offset of value changes: same spelling, different layout. The stale
    # producer must never be treated as compatible with this source snapshot.
    record.write_text(first_record.replace("i32 value;", "i32 prefix;\n        i32 value;")
        .replace("this.value = value", "this.prefix = 0, this.value = value"))
    result = run(root, "build", "cinnabar.yaml", "app")
    assert "Build failed" in output(result) and "source provider snapshot does not match native library: producer requires record" in output(result), output(result)
    print("PASS external CBI fails closed after provider layout change")
    (root / "cinnabar.yaml").write_text(manifest)
    result = run(root, "test", "cinnabar.yaml", "app")
    assert result.returncode == 0 and "PASS app_test" in result.stdout, output(result)
    print("PASS rebuild pairs producer and consumer with the new provider snapshot")
