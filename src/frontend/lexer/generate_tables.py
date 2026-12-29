#!/usr/bin/env python3
"""Generate immutable frontend token tables; --check verifies checked-in data.

The keyword spellings are the exact globally reserved list in Cinnabar's
lexical conventions, with no legacy bootstrap-only reserved words.
The punctuation spelling/kind pairs follow the bootstrap vocabulary; '#' is
its own punctuation token for the self-hosted frontend. The generator is a
maintenance tool only; the compiler builds from the checked-in Cinnabar data.
"""
import argparse
from pathlib import Path

KEYWORDS = """
abandon abstract auto bool break case char class
concept const continue dchar default delete discard do
dynamic else enum export extern f32 f64 fallthrough
false final fn for friend i08 i128 i16
i32 i64 if implicit import include initializer_list inline meta module
mut namespace new nullptr operator override private protected
ptrdiff public raise requires return shared switch template
this thread_local true typename u08 u128 u16 u32
u64 union using usize var virtual void wchar
while yield
""".split()

OPERATORS = [
    ('++', 'punc_plusplus'),
    ('--', 'punc_minusminus'),
    ('==', 'punc_equalequal'),
    ('!=', 'punc_exclamationequal'),
    ('<=', 'punc_lchevron_equal'),
    ('>=', 'punc_rchevron_equal'),
    ('&&', 'punc_ampersandampersand'),
    ('||', 'punc_pipepipe'),
    ('+=', 'punc_plusequal'),
    ('-=', 'punc_minusequal'),
    ('*=', 'punc_starequal'),
    ('/=', 'punc_slashequal'),
    ('%=', 'punc_percentequal'),
    ('&=', 'punc_ampersandequal'),
    ('|=', 'punc_pipeequal'),
    ('^=', 'punc_caretequal'),
    ('<<', 'punc_lchevron_lchevron'),
    ('>>', 'punc_rchevron_rchevron'),
    ('<<=', 'punc_lchevron_lchevron_equal'),
    ('>>=', 'punc_rchevron_rchevron_equal'),
    ('<=>', 'punc_spaceship'),
    ('??', 'punc_questionquestion'),
    ('.*', 'punc_dotstar'),
    ('@', 'punc_at'),
    ('$', 'punc_dollar'),
    ('->', 'punc_arrow'),
    ('->*', 'punc_arrowstar'),
    ('<-', 'punc_left_arrow'),
    ('::', 'punc_coloncolon'),
    ('...', 'punc_ellipsis'),
    ('+', 'punc_plus'),
    ('-', 'punc_minus'),
    ('*', 'punc_star'),
    ('/', 'punc_slash'),
    ('%', 'punc_percent'),
    ('&', 'punc_ampersand'),
    ('|', 'punc_pipe'),
    ('^', 'punc_caret'),
    ('~', 'punc_tilde'),
    ('!', 'punc_exclamation'),
    ('<', 'punc_lchevron'),
    ('>', 'punc_rchevron'),
    ('=', 'punc_equal'),
    ('.', 'punc_dot'),
    (',', 'punc_comma'),
    (';', 'punc_semicolon'),
    (':', 'punc_colon'),
    ('?', 'punc_question'),
    ('[', 'punc_lbracket'),
    (']', 'punc_rbracket'),
    ('{', 'punc_lbrace'),
    ('}', 'punc_rbrace'),
    ('(', 'punc_lparen'),
    (')', 'punc_rparen'),
    ('#', 'punc_hash'),
]

KEYWORD_HEADER = """import <std::string_view>;
import <std::hash_map>;
import "frontend/shared/token.cb";

namespace frontend {
    // Exact globally reserved spellings from the lexical conventions.
    using keyword_entry = std::hash_map_entry<std::string_view, token_kind>;
    const std::hash_map<std::string_view, token_kind> keywords({
"""
KEYWORD_LOOKUP = """
    });

    export fn identifier_kind(std::string_view word) -> token_kind {
        keywords.find(word) ?? {
            case token_kind& kind:
                return kind;
            case void:
                return token_kind::identifier;
        };
    }
}
"""
TRIE_HEADER = 'import <std::string_view>;\nimport "frontend/shared/token.cb";\n\nnamespace frontend {\n    // Fixed operator trie. Node i owns edges [edge_begin[i], edge_begin[i + 1]).\n    // Immutable program-storage arrays; no per-lexer construction or allocation.\n'
TRIE_LOOKUP = """    export fn match_operator(std::string_view source, usize position) -> token {
        if (position >= source.size()) {
            return token(token_kind::end_of_file, position, 0);
        }
        usize node = 0;
        usize cursor = position;
        token_kind result = token_kind::illegal;
        usize length = 1;
        while (cursor < source.size()) {
            usize edge = (usize)edge_begin[node];
            usize end = (usize)edge_begin[node + 1];
            while (edge < end && edge_character[edge] != source.data()[cursor]) {
                ++edge;
            }
            if (edge == end) {
                break;
            }
            node = (usize)edge_child[edge];
            ++cursor;
            if (terminal_kind[node] != token_kind::illegal) {
                result = terminal_kind[node];
                length = cursor - position;
            }
        }
        return token(result, position, length);
    }
}
"""
TOKEN_HEADER = 'import "frontend/shared/identifier.cb";\n\nnamespace frontend {\n    export enum class token_kind : u16 {\n        end_of_file,\n        illegal,\n        identifier,\n        number_literal,\n        string_literal,\n        character_literal,\n'
TOKEN_CLASS = "    export class token {\n      public:\n        token_kind kind;\n        usize offset;\n        usize length;\n        // Zero means no interned spelling. Nonzero IDs belong to the owning token buffer's interner.\n        identifier<usize> symbol;\n\n        fn token(token_kind kind, usize offset, usize length)\n            : this.kind = kind, this.offset = offset, this.length = length {}\n    }\n\n}\n"

def array(type_name, name, count, values, per_line=12):
    rows = [", ".join(map(str, values[i:i + per_line])) for i in range(0, len(values), per_line)]
    return f"    const {type_name}[{count}] {name} = {{\n" + ",\n".join("        " + row for row in rows) + "\n    };\n"


def keywords():
    assert KEYWORDS == sorted(set(KEYWORDS))
    return (KEYWORD_HEADER
            + ",\n".join(f'        keyword_entry("{word}", token_kind::kw_{word})' for word in KEYWORDS)
            + KEYWORD_LOOKUP)


def operator_trie():
    assert len({word for word, _ in OPERATORS}) == len(OPERATORS)
    assert len({kind for _, kind in OPERATORS}) == len(OPERATORS)
    nodes = [{}]
    terminals = ["illegal"]
    for spelling, kind in OPERATORS:
        node = 0
        for byte in spelling:
            if byte not in nodes[node]:
                nodes[node][byte] = len(nodes)
                nodes.append({})
                terminals.append("illegal")
            node = nodes[node][byte]
        terminals[node] = kind
    starts, chars, children = [], [], []
    for node in nodes:
        starts.append(len(chars))
        for byte, child in sorted(node.items()):
            chars.append(byte)
            children.append(child)
    starts.append(len(chars))
    assert len(nodes) <= 65535 and len(chars) <= 65535
    # Verify the serialized table (not just the construction tree) before emission.
    for word, kind in OPERATORS:
        node = 0
        for byte in word:
            edge = next(i for i in range(starts[node], starts[node + 1]) if chars[i] == byte)
            node = children[edge]
        assert terminals[node] == kind
    assert sum(kind != "illegal" for kind in terminals) == len(OPERATORS)
    return (TRIE_HEADER
            + array("u16", "edge_begin", len(starts), starts)
            + array("char", "edge_character", len(chars), [repr(c) for c in chars])
            + array("u16", "edge_child", len(children), children)
            + array("token_kind", "terminal_kind", len(terminals), ["token_kind::" + kind for kind in terminals], 4)
            + "\n" + TRIE_LOOKUP)


def tokens():
    names = ["kw_" + word for word in KEYWORDS] + [kind for _, kind in OPERATORS]
    return TOKEN_HEADER + ",\n".join("        " + name for name in names) + "\n    };\n\n" + TOKEN_CLASS


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="verify generated files without editing them")
    args = parser.parse_args()
    root = Path(__file__).resolve().parent
    for name, source in (("keywords.cb", keywords()), ("operator_trie.cb", operator_trie()), ("token.cb", tokens())):
        path = root / ("../shared/token.cb" if name == "token.cb" else name)
        if args.check:
            if path.read_text(encoding="utf-8") != source:
                raise SystemExit(f"{name} does not match the generated table")
        else:
            path.write_text(source, encoding="utf-8")


if __name__ == "__main__":
    main()
