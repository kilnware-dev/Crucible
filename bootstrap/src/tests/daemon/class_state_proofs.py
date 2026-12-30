"""Concrete receiver state, ownership and reference preservation through vector growth."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
example = Path(__file__).resolve().parents[4] / "examples/construction-proof/vector"
source = (example / "main.cb").read_text()
manifest = (example / "cinnabar.yaml").read_text()

def verify(name, text, failure=None, labels=()):
    with tempfile.TemporaryDirectory(prefix="class-state-" + name) as folder:
        project = Path(folder)
        (project / "main.cb").write_text(text)
        (project / "cinnabar.yaml").write_text(manifest)
        result = subprocess.run([str(compiler), "--batch", "build", str(project / "cinnabar.yaml"), "app"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
        binary = project / ".build/proof" / ("app.exe" if sys.platform == "win32" else "app")
        if failure is None:
            assert result.returncode == 0, (name,result.stdout)
            assert subprocess.run([str(binary), "a", "b"],timeout=10).returncode == 0, name
        else:
            assert result.returncode != 0 and "CAT1010" in result.stdout and failure in result.stdout, (name,result.stdout)
            for label in labels:
                assert label in result.stdout, (name,label,result.stdout)
            assert not binary.exists(),name
        print(name,"PASS",flush=True)

verify("preserved_reference",source)
grow=source.replace("reserve(2)","reserve(1)")
verify("dangling_after_growth",grow,"invalidated lifetime",("lifetime invalidated by this call",))
verify("growth_fresh_reference",grow.replace("  u08& first = bytes[0];","").replace("(i32)first","(i32)bytes[0]"))
verify("index_outside_capacity",source.replace("u08& first = bytes[0];","u08& first = bytes[3];"),
    "call to byte_vector::operator[] does not satisfy inferred requirement",("requirement originates here",))
verify("read_uninitialized_within_capacity",source.replace("u08& first = bytes[0];","u08& first = bytes[1];").replace("if (!@bytes.push_back((u08)9))","if (first == 9)"),
    "initialized")
verify("forgotten_class_release",source.replace("@this.release();",""),"constructed byte lifetimes undiscarded")
verify("second_growth_fresh_reference",grow.replace("  u08& first = bytes[0];","").replace("  return (i32)first + (i32)bytes[1] - 16;",
    "  if (!@bytes.push_back((u08)11)) { return 1; }\n  return (i32)bytes[0] + (i32)bytes[1] + (i32)bytes[2] - 27;"))

# Direct reserve is checked using exactly the same implementation.
before_push="  if (!@bytes.push_back((u08)9)) {"
verify("reference_survives_noop_reserve",source.replace(before_push,
    "  if (!@bytes.reserve(2)) { return 1; }\n"+before_push))
verify("reference_invalidated_by_reserve",source.replace(before_push,
    "  if (!@bytes.reserve(4)) { return 1; }\n"+before_push),
    "invalidated lifetime",("lifetime invalidated by this call",))
runtime=source.replace("  if (!@bytes.reserve(2)) {",
    "  if (argc < 1) { return 0; }\n  if (!@bytes.reserve((usize)argc)) {")
verify("runtime_capacity_explicit_guard",runtime.replace(before_push,
    "  if (bytes.size() >= bytes.capacity()) { return 0; }\n"+before_push))
verify("runtime_capacity_without_guard",runtime,"invalidated lifetime")

record = """class box {
  public:
    fn box() {}
    fn set(mut this, u08 value) { this.value = value; }
    u08 value;
};

fn main(i32 argc, char** argv) -> i32 {
  box first;
  box second;
  @first.set((u08)7);
  u08& reference = first.value;
  @second.set((u08)9);
  return (i32)reference - 7;
}
"""
verify("distinct_receiver_fields",record)
verify("same_receiver_field_alias",record.replace("@second.set((u08)9);","@first.set((u08)9);").replace("reference - 7","reference - 9"))
scope=record[:record.index("fn main")]+"""fn main(i32 argc, char** argv) -> i32 {
  u08* pointer;
  {
    box local;
    @local.set((u08)7);
    pointer = &local.value;
  }
  return (i32)*pointer - 7;
}
"""
verify("field_reference_after_scope",scope,"invalidated lifetime")

# Explicit complete-object endings: abandoning the shell cannot erase a
# separate allocation's construction debt. Indirect relinquishment cannot
# steal the still-owned local object's destruction responsibility.
root=source[:source.index("fn main")]
verify("abandon_empty_vector",root+"""fn main(i32 argc, char** argv) -> i32 {
  byte_vector bytes;
  abandon $bytes;
  return 0;
}
""")
verify("discard_live_vector",source.replace("  return (i32)first + (i32)bytes[1] - 16;","  discard $bytes;\n  return 0;"))
verify("abandon_live_vector",source.replace("  return (i32)first + (i32)bytes[1] - 16;","  abandon $bytes;\n  return 0;"),
    "constructed byte lifetimes undiscarded",("owner abandoned without ending these byte lifetimes",))
verify("indirect_relinquishment_while_owned",root+"""fn main(i32 argc, char** argv) -> i32 {
  byte_vector bytes;
  byte_vector* vector = &bytes;
  discard $*vector;
  abandon $bytes;
  return 0;
}
""","indirect relinquishment requires an object without a destruction responsibility bearer",("main.cb(", "discard $*vector;"))
verify("double_abandon_alias",root+"""fn main(i32 argc, char** argv) -> i32 {
  byte_vector bytes;
  byte_vector* vector = &bytes;
  abandon $bytes;
  abandon $*vector;
  return 0;
}
""","cannot relinquish or end an invalidated object lifetime",("abandon $*vector;",))
verify("field_reference_after_explicit_abandon",record.replace("  @second.set((u08)9);","  abandon $first;"),"invalidated lifetime")

# These are the user's interactive experiments: the reserve outcome itself
# need not be inspected if the later capacity guard selects its success path.
discarded_outcome=source.replace("  if (!@bytes.reserve(2)) {\n    return 1;\n  }",
    "  discard @bytes.reserve(2);\n  if (bytes.capacity() < 1) { return 0; }")
verify("discarded_reserve_result_capacity_guard",discarded_outcome)
two_pushes="  if (!@bytes.push_back((u08)7)) { return 1; }\n  if (!@bytes.push_back((u08)7)) { return 1; }"
retry=discarded_outcome.replace("  if (!@bytes.push_back((u08)7)) {\n    return 1;\n  }",two_pushes).replace(
    "  u08& first = bytes[0];","  u08& first = bytes[0];\n  if (@bytes.reserve(4)) { return 0; }")
verify("failed_reserve_can_succeed_on_retry",retry,"invalidated lifetime")
verify("abandoned_pointer_shell_other_alias_releases",source[:source.index("class byte_vector")]+"""fn main(i32 argc, char** argv) -> i32 {
  mut u08* bytes = (mut u08*)clib::malloc(2);
  if (bytes == nullptr) { return 0; }
  for (usize index = 0; index < 2; ++index) {
    new u08(void) @ (bytes + index);
  }
  mut u08* alias = bytes;
  abandon $bytes;
  for (usize index = 0; index < 2; ++index) {
    discard $alias[index];
  }
  clib::free((mut void*)alias);
  return 0;
}
""")
verify("failed_reserve_then_abandon_owner",retry[:retry.index("  if (!@bytes.push_back((u08)9))")]+
    "  abandon $bytes;\n  return 0;\n}\n","constructed byte lifetimes undiscarded",("owner abandoned without ending these byte lifetimes",))
verify("two_live_references",source.replace("  u08& first = bytes[0];","  u08& first = bytes[0];\n  u08& second = bytes[0];")
    .replace("return (i32)first + (i32)bytes[1] - 16;","return (i32)first + (i32)second - 14;"))
verify("two_references_after_owner_destruction",source.replace("  u08& first = bytes[0];","  u08& first = bytes[0];\n  u08& second = bytes[0];")
    .replace("return (i32)first + (i32)bytes[1] - 16;","discard $bytes;\n  return (i32)second + (i32)first - 14;"),
    "invalidated lifetime")
verify("two_mutable_reference_aliases",source.replace("  u08& first = bytes[0];",
    "  mut u08& first = @bytes[0];\n  mut u08& second = @bytes[0];\n  second = (u08)11;")
    .replace("return (i32)first + (i32)bytes[1] - 16;","return (i32)first + (i32)second - 22;"))

# The nested record graph is distinct for every object and copy.
nested="""class inner {
  i32 value;
};
class outer {
  inner member;
};
fn main(i32 argc, char** argv) -> i32 {
  outer first;
  first.member.value = 7;
  outer second(first);
  i32& reference = first.member.value;
  second.member.value = 9;
  return reference + second.member.value - 16;
}
"""
verify("nested_record_copy",nested)
verify("nested_record_lifetime",nested.replace("return reference + second.member.value - 16;",
    "discard $first;\n  return reference + second.member.value - 16;"),"invalidated lifetime")

# Globals are established in the actual executable initialization context,
# not reset to a fictional default value on each call.
global_scalar="""mut i32 counter = 6;
fn increment() { counter = counter + 1; }
fn main(i32 argc, char** argv) -> i32 {
  increment();
  increment();
  return counter - 8;
}
"""
verify("global_state_across_calls",global_scalar)
global_vector=source.replace("fn main(i32 argc, char** argv) -> i32 {\n  byte_vector bytes;",
    "mut byte_vector bytes;\n\nfn main(i32 argc, char** argv) -> i32 {")
verify("global_vector_process_cleanup",global_vector)
verify("global_vector_cleanup_leak",global_vector.replace("@this.release();",""),
    "construction obligation outstanding")

# Failure conditions must preserve the allocation identity across retries.
retry_growth=root+"""fn main(i32 argc, char** argv) -> i32 {
  byte_vector bytes;
  discard @bytes.reserve(3);
  if (bytes.capacity() < 2) { return 0; }
  discard @bytes.push_back(1);
  mut u08& first = bytes[0];
  discard @bytes.push_back(1);
  discard @bytes.push_back(1);
  discard @bytes.push_back(1);
  if (@bytes.push_back(1)) { return 0; }
  first = 1;
  return 0;
}
"""
verify("doubling_failed_retry_preserves_reference",retry_growth)
verify("single_growth_failed_retry_may_dangle",retry_growth.replace("this.capacity * 2","this.capacity + 1"),
    "invalidated lifetime")
verify("successful_growth_retry_invalidates_reference",retry_growth.replace("if (@bytes.push_back(1))", "if (!@bytes.push_back(1))"),
    "invalidated lifetime")

# Explicit destructors terminate the complete local's lifetime just like discard.
explicit_destructor=record[:record.index("fn main")]+"""fn main(i32 argc, char** argv) -> i32 {
  box object;
  @object.set((u08)7);
  object.~box();
  return 0;
}
"""
# A destructor must actually exist for the explicit form.
explicit_destructor=explicit_destructor.replace("fn box() {}", "fn box() {}\n    fn ~box() {}")
verify("explicit_local_destructor",explicit_destructor)
verify("explicit_destructor_invalidates_reference",explicit_destructor.replace("  object.~box();",
    "  u08& reference = object.value;\n  object.~box();").replace("return 0;", "return (i32)reference - 7;"),
    "invalidated lifetime")

verify("conditional_explicit_destructor",explicit_destructor.replace("  object.~box();",
    "  if (argc > 1) { object.~box(); return 0; }\n  u08& reference = object.value;\n  return (i32)reference - 7;"))

# Structured array elements carry independent lifetimes, rather than one
# opaque aggregate or fabricated ABI byte offsets.
record_array=record[:record.index("fn main")]+"""fn main(i32 argc, char** argv) -> i32 {
  box[2] objects;
  @objects[0].set((u08)7);
  @objects[1].set((u08)9);
  u08& reference = objects[0].value;
  return (i32)reference + (i32)objects[1].value - 16;
}
"""
verify("structured_array_distinct_elements",record_array)
verify("structured_array_out_of_bounds",record_array.replace("@objects[1].set", "usize index = 2;\n  @objects[index].set"),
    "structured array access requires a proved element index")
verify("structured_array_scope_invalidates_element",record[:record.index("fn main")]+"""fn main(i32 argc, char** argv) -> i32 {
  u08* reference;
  {
    box[2] objects;
    @objects[0].set((u08)7);
    reference = &objects[0].value;
  }
  return (i32)*reference - 7;
}
""", "invalidated lifetime")

# A closure capturing a raw pointer carries the exact provenance of its value.
closure="""fn main(i32 argc, char** argv) -> i32 {
  i32 value = 7;
  i32* pointer = &value;
  var callback = [pointer]() -> i32 { return *pointer; };
  return callback() - 7;
}
"""
verify("closure_preserves_capture_provenance",closure)
verify("closure_capture_after_lifetime_end",closure.replace("  return callback() - 7;",
    "  abandon $value;\n  return callback() - 7;"),"invalidated lifetime")

# Consuming a complete owning local transfers the actual lifetime to the
# callee, so aliases observe its end when the consuming call finishes.
consume=record[:record.index("fn main")]+"""fn take(box$ source) -> u08 { return source.value; }
fn main(i32 argc, char** argv) -> i32 {
  box object;
  @object.set((u08)7);
  u08& alias = object.value;
  u08 result = take($object);
  return (i32)result - 7;
}
"""
verify("consuming_call_transfers_complete_local",consume)
verify("consuming_call_invalidates_alias",consume.replace("return (i32)result - 7;",
    "return (i32)alias - 7;"),"invalidated lifetime",("lifetime invalidated by this call",))
verify("consuming_call_distinct_objects",consume.replace("  u08& alias = object.value;",
    "  box another;\n  @another.set((u08)9);\n  u08& alias = another.value;").replace("return (i32)result - 7;",
    "return (i32)result + (i32)alias - 16;"))

# Physical relocation copies the initialized state to a fresh object, then
# ends the old identity rather than extending it through the destination.
move_value=record[:record.index("fn main")]+"""fn main(i32 argc, char** argv) -> i32 {
  box object;
  @object.set((u08)7);
  u08& alias = object.value;
  box moved($object);
  return (i32)moved.value - 7;
}
"""
verify("generated_relocation_transfers_value",move_value)
verify("generated_relocation_invalidates_alias",move_value.replace("(i32)moved.value", "(i32)alias"),"invalidated lifetime")
verify("scalar_relocation_invalidates_alias", """fn main(i32 argc, char** argv) -> i32 {
  i32 value = 7;
  i32& alias = value;
  i32 moved = $value;
  return alias - moved;
}
""", "invalidated lifetime")

# Raised payloads own their compiler-provided backing; propagation transfers
# that backing and the dispatch handler consumes it exactly once.
raised_payload="""mut i32 destroyed = 0;
class failure {
  i32 code;
  fn failure(i32 value) { this.code = value; }
  fn ~failure() { ++destroyed; }
}
fn fail() ! failure { raise failure(7); }
fn propagate() ! failure { fail(); }
fn main(i32 argc, char** argv) -> i32 {
  propagate() ?? { case failure problem: if (problem.code != 7) { return 1; } return 0; };
  return 2;
}
"""
verify("raised_payload_propagates_owned_storage",raised_payload.replace("fn main(i32 argc, char** argv) -> i32 {", "fn handle() -> i32 {") + """fn main(i32 argc, char** argv) -> i32 {
  if (handle() != 0 || destroyed != 1) { return 1; }
  return 0;
}
""")
verify("raised_payload_pointer_dangles_after_handler",raised_payload[:raised_payload.index("fn main")]+"""fn escape() -> i32* {
  propagate() ?? { case failure problem: return &problem.code; };
  return nullptr;
}
fn main(i32 argc, char** argv) -> i32 {
  return *escape();
}
""", "invalidated lifetime")

# Physical storage can survive destruction, but replacement must have a new
# lifetime identity. Address equality never restores the old typed alias.
reuse=(Path(__file__).resolve().parents[4] / "tests/06_memory/pointers_and_references/pointer_storage_reuse.cb").read_text()
verify("complete_class_storage_reuse",reuse)
verify("old_alias_after_class_reconstruction",reuse.replace("    discard $fresh;",
    "    if (old->value != 42) { return 7; }\n    discard $fresh;"),"invalidated lifetime")
verify("replacement_lifetime_requires_destroy",reuse.replace("    discard $fresh;", "    return 0;"),"placement-constructed object still alive")
verify("class_placement_over_live_object",reuse.replace("    item.~Item();", "    // leave the original object alive").replace("if (destroyed != 7)", "if (destroyed != 0)"),
    "vacant complete-object storage")

# Extraction vacates a member slot, not the entire enclosing object. A
# replacement resumes the original slot's destruction order with fresh provenance.
member_reuse=(Path(__file__).resolve().parents[4] / "tests/08_lifetime/objects/reconstructed_member_order.cb").read_text()
verify("reconstructed_member_retains_destruction_order",member_reuse)
verify("old_member_alias_after_reconstruction",member_reuse.replace("        trace = 0;",
    "        if (storage->identifier != 1) { return 7; }\n        trace = 0;"),"invalidated lifetime")
verify("missing_member_at_enclosing_destruction",member_reuse.replace("        new Part(1) @ (storage);", ""),
    "unoccupied member")
verify("abandon_enclosing_object_with_extracted_member",member_reuse.replace("        new Part(1) @ (storage);", "        abandon $owner;").replace("    if (trace != 21) { return 1; }", "    if (trace != 0) { return 1; }"))

# Destruction ends each member as its own destructor returns, not all at
# the end of the enclosing object. Later sibling destructors may not use it.
sibling="""i32* saved;
class part {
  i32 value;
  fn ~part() { if (this.value == 1) { discard *saved; } }
}
class owner { part first; part second; }
fn main(i32 argc, char** argv) -> i32 {
  owner value;
  value.first.value = 1;
  value.second.value = 2;
  saved = &value.second.value;
  return 0;
}
"""
verify("destructor_cannot_read_already_destroyed_sibling",sibling,"invalidated lifetime")
verify("destructor_may_read_not_yet_destroyed_sibling",sibling.replace("this.value == 1", "this.value == 2").replace("saved = &value.second.value", "saved = &value.first.value"))

# A consuming call can also extract a member; its destructor responsibility
# belongs to the callee until it ends, while the enclosing object stays live.
member_consume=member_reuse
member_consume=member_consume.replace("fn main(i32 argc, char** argv) -> i32 {", "fn consume(Part$ part) {}\nfn main(i32 argc, char** argv) -> i32 {")
member_consume=member_consume.replace("discard $owner.first;", "consume($owner.first);")
verify("consuming_member_call_allows_reconstruction",member_consume)
verify("consuming_member_call_invalidates_alias",member_consume.replace("        trace = 0;", "        if (storage->identifier != 1) { return 7; }\n        trace = 0;"),"invalidated lifetime")
custom_member=member_reuse.replace("    fn ~Part()", "    fn Part(Part$ source) { this.identifier = source.identifier; }\n    fn ~Part()")
verify("custom_consuming_move_of_member",custom_member)

# Abandoning a whole structured array ends all element lifetimes, without
# making the numerical address values illegal to copy or compare.
array_abandon=record_array.replace("  return (i32)reference + (i32)objects[1].value - 16;",
    "  box* pointer = &objects[0];\n  abandon $objects;\n  box* copied = pointer;\n  if (copied != pointer) { return 1; }\n  return 0;")
verify("whole_array_abandon_invalidates_element_lifetimes",array_abandon)
verify("abandoned_array_element_access",array_abandon.replace("  return 0;", "  return (i32)copied->value - 7;"),"invalidated lifetime")

# Class size and alignment come from the selected backend's actual ABI
# layout, including tail padding, rather than a guessed field-size sum.
abi_layout="""class padded { i32 number; u08 a; u08 b; u08 c; }
fn main(i32 argc, char** argv) -> i32 {
  if (#sizeof(padded) != 8 || #alignof(padded) != 4) { return 1; }
  return 0;
}
"""
verify("native_record_size_and_alignment",abi_layout)
verify("native_record_layout_refines_path",abi_layout.replace("  return 0;",
    "  u08[1] bytes; u08* pointer = &bytes[0]; return (i32)pointer[1];"),"bytes are proven available")

verify("null_class_pointer_diagnostic",record[:record.index("fn main")]+'''fn main(i32 argc, char** argv) -> i32 {
    box* pointer = nullptr;
    return (i32)pointer->value;
}
''',"cannot access 'box' through a null pointer")

# By-value arguments materialized through an implicit copy have a caller
# construction slot and a distinct callee parameter. The former ends at the
# call handoff, rather than surviving until the next iteration reuses it.
by_value_loop = '''class A {
    usize index;
    fn A(usize index) : this.index = index {}
    implicit fn A(A& other) : this.index = other.index {}
    fn operator==(this, A other) -> bool { return this.index == other.index; }
}
fn main(i32 argc, char** argv) -> i32 {
    A a(1);
    A b(2);
    for (usize index = 0; index < 2; ++index) {
        if (a == b) { return 1; }
    }
    return 0;
}
'''
verify("by_value_copy_in_loop",by_value_loop)
verify("by_value_parameter_alias_invalid_at_return",by_value_loop.replace(
    "fn main(i32 argc, char** argv) -> i32 {", "fn borrow(A value) -> usize* { return &value.index; }\nfn main(i32 argc, char** argv) -> i32 {").replace(
    "    return 0;\n}", "    usize* old = borrow(a);\n    return (i32)*old - 1;\n}"),"lifetime")
copy_lifetime = '''mut i32 copied = 0;
mut i32 destroyed = 0;
class A {
    i32 value;
    fn A(i32 value) : this.value = value {}
    implicit fn A(A& other) : this.value = other.value { ++copied; }
    fn ~A() { ++destroyed; }
}
fn read(A value) -> i32 { return value.value; }
fn main(i32 argc, char** argv) -> i32 {
    A a(7);
    for (usize index = 0; index < 2; ++index) {
        if (read(a) != 7) { return 1; }
    }
    if (copied != 2 || destroyed != 2) { return 2; }
    return 0;
}
'''
verify("by_value_copy_destroys_parameter_once",copy_lifetime)
