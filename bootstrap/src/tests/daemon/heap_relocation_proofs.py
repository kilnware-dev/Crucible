"""Actual placement construction and relocation over independent heap storage."""
import json
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
providers = pathlib.Path(__file__).resolve().parents[4] / "libs"
manifest = ('version: "2026.12"\nproviders:\n  - type: directory\n    path: ' +
            json.dumps(providers.as_posix()) +
            '\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n')

scalar = """include <clib>;
import <clib>;
fn main(i32 argc, char** argv) -> i32 {
  mut i32* a = (mut i32*)clib::malloc(8);
  if (a == nullptr) { return 0; }
  mut i32* b = (mut i32*)clib::malloc(8);
  if (b == nullptr) { clib::free((mut void*)a); return 0; }
  i32 x = 7;
  new i32($x) @ (a);
  new i32(9) @ (a + 1);
  new i32($a[0]) @ (b);
  new i32($a[1]) @ (b + 1);
  clib::free((mut void*)a);
  i32 result = b[0] + b[1] - 16;
  discard $b[0];
  discard $b[1];
  clib::free((mut void*)b);
  return result;
}
"""

record = """include <clib>;
import <clib>;
class A {
  i32 x;
  fn A(i32 x) : this.x = x {}
  fn ~A() {}
}
fn main(i32 argc, char** argv) -> i32 {
  mut A* a = (mut A*)clib::malloc(#sizeof(A) * 2);
  if (a == nullptr) { return 0; }
  mut A* b = (mut A*)clib::malloc(#sizeof(A) * 2);
  if (b == nullptr) { clib::free((mut void*)a); return 0; }
  A x(7);
  new A($x) @ (a);
  new A(9) @ (a + 1);
  new A($a[0]) @ (b);
  new A($a[1]) @ (b + 1);
  clib::free((mut void*)a);
  i32 result = b[0].x + b[1].x - 16;
  discard $b[0];
  discard $b[1];
  clib::free((mut void*)b);
  return result;
}
"""


def verify(name, source, valid, diagnostic="CAT1010", std=False):
    with tempfile.TemporaryDirectory(prefix="heap-relocation-" + name) as folder:
        root = pathlib.Path(folder)
        platform = "Windows" if sys.platform == "win32" else "Linux"
        target = ('defaults:\n  platform: native\nplatforms:\n  native:\n    triple: host\n    types:\n      - std::platform::' + platform + '\n') if std else ""
        (root / "cinnabar.yaml").write_text(manifest + target)
        (root / "main.cb").write_text(source)
        result = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                                cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, timeout=90)
        exe = root / ".build/debug" / ("native" if std else "") / ("app.exe" if sys.platform == "win32" else "app")
        if valid:
            assert result.returncode == 0, (name, result.stdout)
            assert subprocess.run([str(exe)], cwd=root, timeout=10).returncode == 0, name
        else:
            assert result.returncode != 0 and diagnostic in result.stdout, (name, result.stdout)
            assert not exe.exists(), name
        print(name, "PASS", flush=True)


verify("scalar", scalar, True)
verify("class", record, True)
verify("uninitialized_move", scalar.replace("new i32(9)", "new i32(void)"), False)
verify("overlapping_move", scalar.replace("new i32($a[0]) @ (b)", "new i32($a[0]) @ (a)"), False)
verify("old_object_alias", scalar.replace("new i32($a[0]) @ (b);",
    "i32* stale = &a[0]; new i32($a[0]) @ (b); discard *stale;"), False)
verify("old_allocation_alias", scalar.replace("i32 result = b[0] + b[1] - 16;",
    "i32 result = a[0] + b[1] - 16;"), False)
verify("double_free", scalar.replace("i32 result = b[0] + b[1] - 16;",
    "clib::free((mut void*)a); i32 result = b[0] + b[1] - 16;"), False)
verify("forgotten_relocation", scalar.replace("new i32($a[1]) @ (b + 1);", "new i32(9) @ (b + 1);"), False)
verify("double_end", scalar.replace("discard $b[0];", "discard $b[0]; discard $b[0];"), False)
verify("class_alias", record.replace("new A($a[0]) @ (b);",
    "A& stale = a[0]; new A($a[0]) @ (b); discard stale.x;"), False)

owner = """include <clib>;
import <clib>;
class Owner {
  mut u08* p;
  fn Owner(mut u08* p) : this.p = p {}
  fn Owner(Owner$ other) : this.p = other.p { abandon $other; }
  fn ~Owner() { clib::free((mut void*)this.p); }
}
fn main(i32 argc, char** argv) -> i32 {
  mut u08* p = (mut u08*)clib::malloc(1);
  if (p == nullptr) { return 0; }
  *p = 7;
  Owner old(p);
  Owner moved($old);
  return (i32)*p - 7;
}
"""
verify("consume_abandon_resource_transfer", owner, True)
verify("consume_abandon_requires_temporary_reference", owner.replace("abandon $other;", "abandon other;"), False, "abandon requires a responsibility-bearing temporary reference")
verify("consume_abandon_orphan_resource", owner.replace("this.p = other.p", "this.p = nullptr"), False)
verify("consume_abandon_stale_shell", owner.replace("Owner moved($old);", "Owner& stale = old; Owner moved($old); discard stale.p;"), False)
verify("consume_abandon_duplicate_release", owner.replace("abandon $other;", "clib::free((mut void*)other.p); abandon $other;"), False)
verify("retired_slot_does_not_revive_stale_scalar", scalar.replace("new i32($a[0]) @ (b);",
    "i32* stale = &a[0]; new i32($a[0]) @ (b); new i32(11) @ (a); discard *stale;"),
    False, "invalidated lifetime of a scalar placement object")
verify("retired_slot_constructs_fresh_scalar", scalar.replace("new i32($a[0]) @ (b);",
    "new i32($a[0]) @ (b); new i32(11) @ (a); if (a[0] != 11) { return 7; } discard $a[0];"), True)

heap_owner = owner.replace("  Owner old(p);\n  Owner moved($old);", """  mut Owner* first = (mut Owner*)clib::malloc(#sizeof(Owner));
  if (first == nullptr) { clib::free((mut void*)p); return 0; }
  mut Owner* second = (mut Owner*)clib::malloc(#sizeof(Owner));
  if (second == nullptr) {
    clib::free((mut void*)first); clib::free((mut void*)p); return 0;
  }
  new Owner(p) @ (first);
  new Owner($first[0]) @ (second);
  clib::free((mut void*)first);
  i32 observed = (i32)*p;
  discard $second[0];
  clib::free((mut void*)second);""").replace("return (i32)*p - 7;", "return observed - 7;")
verify("consume_placement_owner_transfer", heap_owner, True)

vector = """include <std>;
import <std::vector>;
fn main(i32 argc, char** argv) -> i32 {
  std::vector<i32> values;
  @values.push_back(7) ?? { case void: yield; default: return 1; };
  @values.reserve(16) ?? { case void: yield; default: return 2; };
  return values.data()[0] - 7;
}
"""
verify("actual_std_vector_growth", vector, True, std=True)
verify("actual_std_vector_stale_allocation_alias", vector.replace(
    "@values.reserve(16)", "i32* stale = values.data(); @values.reserve(16)").replace(
    "return values.data()[0] - 7;", "return stale[0] - 7;"), False, std=True)

vector_owner = owner.replace("include <clib>;", "include <std>;\ninclude <clib>;\nimport <std::vector>;").replace(
    "  Owner moved($old);", """  std::vector<Owner> values;
  @values.push_back($old) ?? { case void: yield; default: return 1; };
  @values.reserve(16) ?? { case void: yield; default: return 2; };""")
verify("actual_std_vector_consuming_owner_growth", vector_owner, True, std=True)


# An owning allocation result retains its backing identity. A typed pointer
# returned from a pre-existing owner's storage is an object designation.
ownership_return = """include <clib>;
import <clib>;
fn allocate() -> mut i32* {
    mut i32* storage = (mut i32*)clib::malloc(#sizeof(i32));
    if (storage == nullptr) { return nullptr; }
    new i32(7) @ (storage);
    return storage;
}
fn borrow(mut i32* storage) -> mut i32* { return storage; }
fn main(i32 argc, char** argv) -> i32 {
    mut i32* storage = allocate();
    if (storage == nullptr) { return 0; }
    i32 before = storage[0];
    discard $storage[0];
    new i32(9) @ (storage);
    i32 after = storage[0];
    discard $storage[0];
    clib::free((mut void*)storage);
    return before + after - 16;
}
"""
verify("owning_scalar_allocation_return", ownership_return, True)
borrowed_copy = ownership_return.replace("i32 before = storage[0];",
    "mut i32* borrowed = borrow(storage); mut i32* copied = borrowed; i32 before = storage[0];").replace(
    "i32 after = storage[0];", "i32 after = copied[0];")
verify("borrowed_scalar_pointer_copy_does_not_revive", borrowed_copy,
    False, "invalidated lifetime of a scalar placement object")
borrowed_cast = borrowed_copy.replace("mut i32* copied = borrowed;",
    "mut void* erased = (mut void*)borrowed; mut i32* copied = (mut i32*)erased;")
verify("borrowed_scalar_pointer_cast_does_not_revive", borrowed_cast,
    False, "invalidated lifetime of a scalar placement object")

# A pointer returned by vector.data() can already designate its first
# placement object's identity. Indexing must navigate its proved backing
# allocation without losing the generation of either the source or target.
record_vector = '''include <std>;
import <std::vector>;
class A {
    usize first;
    usize second;
    fn A(usize first, usize second) : this.first = first, this.second = second {}
}
fn main(i32 argc, char** argv) -> i32 {
    std::vector<A> values;
    @values.push_back(A(1,2)) ?? { case void: yield; default: return 1; };
    @values.push_back(A(3,4)) ?? { case void: yield; default: return 2; };
    for (usize index = 0; index < values.size(); ++index) {
        A& element = values.data()[index];
        if (element.first != index * 2 + 1) { return 3; }
    }
    return (i32)values.data()[1].second - 4;
}
'''
verify("actual_std_vector_multiple_record_elements", record_vector, True, std=True)
retired_record=record_vector.replace("return (i32)values.data()[1].second - 4;", """A* old = values.data() + 1;
    @values.pop_back();
    @values.push_back(A(5,6)) ?? { case void: yield; default: return 4; };
    return (i32)old[0].second - 6;""")
verify("actual_std_vector_record_alias_does_not_revive", retired_record, False, "object lifetime has ended", std=True)
verify("actual_std_vector_record_fresh_reconstruction", retired_record.replace("old[0].second", "values.data()[1].second"), True, std=True)
verify("actual_std_vector_record_unconstructed_element", record_vector.replace("values.data()[1].second", "values.data()[2].second"), False, "CAT1010", std=True)
verify("actual_std_vector_record_retired_base_offset", record_vector.replace("return (i32)values.data()[1].second - 4;", """A* old = values.data();
    @values.clear();
    @values.push_back(A(5,6)) ?? { case void: yield; default: return 4; };
    @values.push_back(A(7,8)) ?? { case void: yield; default: return 5; };
    return (i32)old[1].second - 8;"""), False, "object lifetime has ended", std=True)
