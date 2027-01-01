"""Certified positive byte extents at strict native allocation boundaries."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repository = pathlib.Path(__file__).resolve().parents[4]
# The strict aligned-heap preflight and acquire are Windows provider contracts.
# --batch check validates the target without executing or linking its CRT.
manifest = f'''version: "2026.12"
defaults:
  profile: checked
  platform: win
platforms:
  win:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:
  checked:
    optimization: O0
    proofs: true
    tests: false
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - "{(repository / "libs").as_posix()}"
'''
pre = '''include <clib>;
import <clib>;
include <std>;
import <std::limits>;
import <std::vector>;
import <std::memory>;
import <std::error>;
fn main(i32 argc, char** argv) -> i32 {
'''
inputs = '''    if (argc <= 0 || argc > 128) { return 0; }
    usize lower = (usize)(argc - 1);
    usize upper = (usize)(u08)argv[0][0];
'''
order = '''    if (upper <= lower) { return 0; }
'''
strict = '''    mut void* memory = clib::_aligned_malloc(size, 8);
    clib::_aligned_free(memory);
    return 0;
}
'''
# These extents are computed before the guarding comparison. Their local
# interval still contains zero, but their immutable certified DAG and the
# later verified order prove upper > lower >= 0. No branch or operation is
# skipped, and multiplication/addition is non-wrapping on these bounded inputs.
product = pre + inputs + '    usize size = upper * 8;\n' + order + strict
converted = pre + inputs + '    u32 small = (u32)upper;\n    usize size = (usize)small * 8;\n' + order + strict
summed = pre + inputs + '    usize size = upper + lower;\n' + order + strict
vector = pre + inputs + '''    std::vector<i32> values;
    @values.reserve(lower) ?? { case void: yield; default: return 0; };
''' + order + '''    @values.reserve(upper) ?? { case void: yield; default: return 0; };
    return 0;
}
'''
normalized = pre + '''    mut void* memory = std::malloc(0, 8) ?? {
        case mut void* allocation: yield allocation;
        default: return 0;
    };
    std::free(memory);
    return 0;
}
'''
zero = pre + '    usize size = 0;\n' + strict
unguarded = pre + inputs + '    usize size = upper * 8;\n' + strict
exact_wrap = pre + '    usize size = usize::max + 1;\n' + strict
possible_wrap = pre + inputs + '    usize size = upper * (usize::max / 2 + 1);\n' + order + strict
bad_alignment = pre + '    usize size = 8;\n' + strict.replace('size, 8','size, 3')

nonzero = 'acquisition requires a proved nonzero byte count'
alignment = 'acquisition alignment must be proved a positive power of two'
cases = [
    ('product_before_guard', product, None),
    ('conversion_chain_before_guard', converted, None),
    ('sum_before_guard', summed, None),
    ('ordinary_vector_reserves', vector, None),
    ('std_malloc_normalizes_zero', normalized, None),
    ('strict_zero_rejected', zero, nonzero),
    ('unguarded_zero_possible', unguarded, nonzero),
    ('exact_unsigned_wrap_to_zero', exact_wrap, nonzero),
    ('uncertified_wrapping_product', possible_wrap, nonzero),
    ('invalid_alignment_stays_rejected', bad_alignment, alignment),
]
for name, code, diagnostic in cases:
    with tempfile.TemporaryDirectory(prefix="nonzero-allocation-") as work:
        root = pathlib.Path(work)
        config = root / "cinnabar.yaml"
        config.write_text(manifest)
        (root / "main.cb").write_text(code)
        result = subprocess.run([str(compiler),"--batch","check",str(config),"app"],
            cwd=root,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        if diagnostic:
            assert result.returncode != 0 and 'CAT1010' in result.stdout, (name,result.stdout)
            assert diagnostic in result.stdout, (name,result.stdout)
        else:
            assert result.returncode == 0, (name,result.stdout)
        print(name,"PASS",flush=True)
