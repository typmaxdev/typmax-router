#!/usr/bin/env node
// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The typmax-router authors
// Copied byte for byte below this header from typmax-editor's scripts/copy-check.mjs (feat/copy-check, bc45cb6309b3),
// the editor's own MIT code; keep the two in step. Here it checks tools/ and tests/ (MIT) against vendor/kicad:
//   node tools/copy-check.mjs --kicad vendor/kicad --paths tools,tests --allow tools/copy-check-allow.json
// THE COPY CHECK (the owner's ruling of 2026-12-07; docs/routing-stage1-spec.md R-44). KiCad's source may be read;
// none of its code, comments, names or structure may be copied. This compares our code with a KiCad source tree and
// names every place the two look copied, so "nothing copied" in a reading record is something a machine has checked.
//
// The KiCad tree is the one typmax-router vendors (`vendor/kicad/` of typmaxdev/typmax-router at the commit
// router-pin.json names). Give its path as `--kicad <dir>` or KICAD_SRC; with neither the check says it was skipped
// and exits 0, so a machine without the tree still passes the gate.
//
// WHAT IS COMPARED. Ours: every code file git tracks (TS/JS, Rust, Python, shell, C/C++), `vendor/` aside (other
// projects' files, kept byte for byte); a board, symbol or footprint file is data, never read. KiCad's: every C/C++
// file of the tree given, which for typmax-router's vendor/kicad is the router's closure of KiCad 10.0.7 (160 files:
// pcbnew/router/, the kimath and core headers and sources it reaches, Clipper2 and the R-tree), not all of KiCad. A
// record that read KiCad source outside that closure runs the check against a checkout that holds it (--kicad).
// The structure detector matches token runs, in or out of order within a function; a port that rewrites the control
// flow itself (a `for` turned into a `while` with early returns) is beyond it, and that is what review is for.
//
// Four detectors, each over our files and KiCad's:
//   comment     a run of COMMENT_WORDS or more consecutive words of a comment (lower-cased, letters and digits only)
//               that is also in a KiCad comment
//   string      a string literal of STRING_CHARS or more characters equal to a KiCad one, or a run of STRING_WORDS
//               words shared with one
//   structure   a run of STRUCTURE_TOKENS or more tokens equal in both after every name and literal is read as one
//               symbol and the languages' differences are folded away (declarations, types, `;`, `:`, `===`, `?.`,
//               `->`, `::`): a pasted function, its names changed or not, C++ turned into TypeScript or not
//   identifier  a name KiCad declares (a class, struct, enum, enum member, macro or function) that is distinctive
//               (two words or more, and long) and that our code also uses, compared lower-cased without `_`
// The allowlist (docs/copy-check-allow.json) names what interop legitimately shares with KiCad, each entry with its
// reason: file-format keywords, layer names, DRC/ERC keys, and the generated files that are not code we wrote.
//
// Usage:
//   node scripts/copy-check.mjs [--kicad <dir>] [--root <dir>] [--paths a,b] [--allow <file>] [--since <base>]
//                               [--files f1,f2] [--json]
// --paths limits ours to those folders (default: every tracked file); --since to the files changed since
// merge-base(<base>, HEAD), and names every allowlist entry the change adds; --files to those files.
// Exit 0: no hit; 1: a hit the allowlist does not name; 2: bad arguments or an unreadable tree or allowlist;
// 0 with a `skipped` line when no KiCad tree is given (`pnpm gate` reports its step SKIPPED then).
import { execFileSync } from "node:child_process";
import { existsSync, readFileSync, readdirSync, realpathSync, statSync } from "node:fs";
import { dirname, join, relative, sep } from "node:path";
import { fileURLToPath } from "node:url";

export const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");
// every tracked file (no pathspec), less SKIP_PREFIXES
export const DEFAULT_PATHS = Object.freeze([]);
export const SKIP_PREFIXES = Object.freeze(["vendor/"]);
export const DEFAULT_ALLOW = "docs/copy-check-allow.json";

// the thresholds, tuned on the editor's tree against typmax-router's vendored KiCad 10.0.7 (the PR that added this
// file says how): long enough that shared vocabulary and idiom do not reach them, short enough that a pasted comment,
// literal or function does
export const COMMENT_WORDS = 12;
export const STRING_CHARS = 24;
export const STRING_WORDS = 8;
export const STRUCTURE_TOKENS = 50;
export const STRUCTURE_K = 16;
export const STRUCTURE_KINDS = 10;
export const COMMON_KGRAM = 8;
export const STRUCTURE_GAP = 16;
export const STRUCTURE_SPAN = 96;
export const TYPE_NAME_CHARS = 8;
export const MEMBER_NAME_CHARS = 10;
export const FUNCTION_NAME_CHARS = 14;

const OURS_EXT = new Map([
  [".ts", "js"], [".tsx", "js"], [".mts", "js"], [".cts", "js"], [".js", "js"], [".mjs", "js"], [".cjs", "js"],
  [".rs", "rs"], [".py", "py"], [".sh", "sh"],
  [".c", "c"], [".cc", "c"], [".cpp", "c"], [".cxx", "c"], [".h", "c"], [".hh", "c"], [".hpp", "c"], [".hxx", "c"],
]);
const KICAD_EXT = new Map([[".c", "c"], [".cc", "c"], [".cpp", "c"], [".cxx", "c"], [".h", "c"], [".hh", "c"], [".hpp", "c"], [".hxx", "c"]]);
const SKIP_DIRS = new Set(["node_modules", ".git", "target", "dist", "build", ".kernel", ".engine", ".ngspice"]);

const ext = (p) => {
  const i = p.lastIndexOf(".");
  return i < 0 || i < p.lastIndexOf("/") ? "" : p.slice(i).toLowerCase();
};
const posix = (p) => p.split(sep).join("/");

// ---------------------------------------------------------------------------------------------------------------
// The lexer: one pass for C, C++, TypeScript, JavaScript, Rust and Python. It is not a parser; it only has to tell a
// comment, a string, a name, a number and an operator apart well enough that the detectors read the same thing twice.

const OPS = [
  ">>>=", "...", "===", "!==", "**=", "<<=", ">>=", "<=>", "->*", "&&=", "||=", "??=",
  "=>", "->", "::", "==", "!=", "<=", ">=", "&&", "||", "??", "?.", "++", "--", "+=", "-=", "*=", "/=", "%=",
  "&=", "|=", "^=", "<<", "**",
];
const ID_START = /[A-Za-z_$]/;
const ID_PART = /[A-Za-z0-9_$]/;
// after one of these a `/` divides: it follows an operand
const CLOSES_OPERAND = new Set([")", "]", "}", "++", "--"]);
const REGEX_AFTER_WORD = new Set(["return", "typeof", "case", "do", "else", "in", "of", "new", "delete", "void", "throw", "yield", "await"]);

/**
 * `text` read as `lang` ("c", "js", "rs", "py" or "sh"): its comments ({line, text}), its string literals ({line, text})
 * and its tokens ({kind: "id"|"num"|"str"|"op", v, line}). A comment or string spanning lines carries its first line.
 */
export function lex(text, lang) {
  const comments = [];
  const strings = [];
  const tokens = [];
  const n = text.length;
  let i = 0;
  let line = 1;
  let lineStart = true; // only whitespace since the last newline (a C preprocessor line starts here)
  const advance = (to) => {
    for (let j = i; j < to && j < n; j++) if (text[j] === "\n") line++;
    i = Math.min(to, n);
  };
  const prevSignificant = () => (tokens.length ? tokens[tokens.length - 1] : null);
  const hashComment = lang === "py" || lang === "sh";
  // where a `'` or a `/` last failed to close: none before that line's end is tried again (else one long line of
  // stray quotes is read in quadratic time)
  let quoteFailEnd = -1;
  let regexFailEnd = -1;
  while (i < n) {
    const c = text[i];
    if (c === "\n") { line++; i++; lineStart = true; continue; }
    if (c === " " || c === "\t" || c === "\r" || c === "\f" || c === "\v") { i++; continue; }
    const at = line;
    const wasLineStart = lineStart;
    lineStart = false;
    // comments
    if (hashComment && c === "#") {
      let e = text.indexOf("\n", i);
      if (e < 0) e = n;
      comments.push({ line: at, text: text.slice(i + 1, e) });
      i = e;
      continue;
    }
    if (!hashComment && c === "/" && text[i + 1] === "/") {
      let e = text.indexOf("\n", i);
      if (e < 0) e = n;
      comments.push({ line: at, text: text.slice(i + 2, e) });
      i = e;
      continue;
    }
    if (!hashComment && c === "/" && text[i + 1] === "*") {
      let e = text.indexOf("*/", i + 2);
      e = e < 0 ? n : e + 2;
      comments.push({ line: at, text: text.slice(i + 2, Math.max(i + 2, e - 2)) });
      advance(e);
      continue;
    }
    // a C preprocessor line: skipped whole (its continuation lines too); its `//` tail is dropped with it
    if (lang === "c" && c === "#" && wasLineStart) {
      let e = i;
      while (e < n) {
        const nl = text.indexOf("\n", e);
        if (nl < 0) { e = n; break; }
        if (text[nl - 1] === "\\" || (text[nl - 1] === "\r" && text[nl - 2] === "\\")) { e = nl + 1; continue; }
        e = nl;
        break;
      }
      const body = text.slice(i, e);
      const def = /^#[ \t]*define[ \t]+([A-Za-z_][A-Za-z0-9_]*)/.exec(body);
      if (def) tokens.push({ kind: "define", v: def[1], line: at });
      advance(e);
      continue;
    }
    // Python's triple-quoted strings are its doc comments
    if (lang === "py" && (text.startsWith('"""', i) || text.startsWith("'''", i))) {
      const q = text.slice(i, i + 3);
      let e = text.indexOf(q, i + 3);
      e = e < 0 ? n : e + 3;
      comments.push({ line: at, text: text.slice(i + 3, Math.max(i + 3, e - 3)) });
      advance(e);
      tokens.push({ kind: "str", v: "", line: at });
      continue;
    }
    // C++ raw strings: R"delim( … )delim" (with an optional u8/u/U/L prefix)
    if (lang === "c") {
      const raw = /^(?:u8|u|U|L)?R"([^()\\ \t\n]{0,16})\(/.exec(text.slice(i, i + 24));
      if (raw) {
        const close = `)${raw[1]}"`;
        const start = i + raw[0].length;
        let e = text.indexOf(close, start);
        const body = text.slice(start, e < 0 ? n : e);
        e = e < 0 ? n : e + close.length;
        strings.push({ line: at, text: body });
        tokens.push({ kind: "str", v: body, line: at });
        advance(e);
        continue;
      }
    }
    // a Rust raw string: r"…", r#"…"#, br##"…"## (no escapes; it ends at the quote and as many #s as it began with)
    if (lang === "rs" && (c === "r" || (c === "b" && text[i + 1] === "r"))) {
      const raw = /^b?r(#*)"/.exec(text.slice(i, i + 40));
      if (raw && (i === 0 || !ID_PART.test(text[i - 1]))) {
        const close = `"${raw[1]}`;
        const start = i + raw[0].length;
        let e = text.indexOf(close, start);
        const body = text.slice(start, e < 0 ? n : e);
        e = e < 0 ? n : e + close.length;
        strings.push({ line: at, text: body });
        tokens.push({ kind: "str", v: body, line: at });
        advance(e);
        continue;
      }
    }
    // a Rust lifetime (`'a` not followed by a closing quote): one operator, never a string
    if (lang === "rs" && c === "'" && ID_START.test(text[i + 1] ?? "") && text[i + 2] !== "'") {
      tokens.push({ kind: "op", v: "'", line: at });
      i++;
      continue;
    }
    // strings
    if (c === "'" && i < quoteFailEnd) {
      tokens.push({ kind: "op", v: "'", line: at });
      i++;
      continue;
    }
    if (c === '"' || c === "'" || (c === "`" && lang === "js")) {
      let j = i + 1;
      let ok = false;
      while (j < n) {
        const d = text[j];
        if (d === "\\") { j += 2; continue; }
        if (d === c) { ok = true; break; }
        if (d === "\n" && c !== "`") break;
        j++;
      }
      if (!ok && c === "'") { // a Rust lifetime, a C++ digit separator or a stray quote: one operator
        quoteFailEnd = j;
        tokens.push({ kind: "op", v: "'", line: at });
        i++;
        continue;
      }
      const body = text.slice(i + 1, Math.min(j, n));
      strings.push({ line: at, text: body });
      tokens.push({ kind: "str", v: body, line: at });
      advance(j + 1);
      continue;
    }
    // a JavaScript regular expression literal, where an operand may start
    if (c === "/" && lang === "js" && i >= regexFailEnd) {
      const p = prevSignificant();
      const operand = p === null || (p.kind === "op" && !CLOSES_OPERAND.has(p.v)) || (p.kind === "id" && REGEX_AFTER_WORD.has(p.v));
      if (operand) {
        let j = i + 1;
        let inClass = false;
        let ok = false;
        while (j < n && text[j] !== "\n") {
          const d = text[j];
          if (d === "\\") { j += 2; continue; }
          if (d === "[") inClass = true;
          else if (d === "]") inClass = false;
          else if (d === "/" && !inClass) { ok = true; break; }
          j++;
        }
        if (ok) {
          j++;
          while (j < n && /[a-z]/i.test(text[j])) j++;
          tokens.push({ kind: "str", v: text.slice(i, j), line: at });
          i = j;
          continue;
        }
        regexFailEnd = j;
      }
    }
    if (ID_START.test(c)) {
      let j = i + 1;
      while (j < n && ID_PART.test(text[j])) j++;
      // Python's and Rust's string prefixes (r"…", b"…", f"…", br"…")
      const word = text.slice(i, j);
      if ((lang === "py" || lang === "rs") && /^(?:r|b|f|u|br|rb|fr|rf)$/i.test(word) && (text[j] === '"' || text[j] === "'")) {
        i = j;
        lineStart = false;
        continue;
      }
      tokens.push({ kind: "id", v: word, line: at });
      i = j;
      continue;
    }
    if (/[0-9]/.test(c) || (c === "." && /[0-9]/.test(text[i + 1] ?? ""))) {
      let j = i + 1;
      const hex = c === "0" && (text[i + 1] === "x" || text[i + 1] === "X");
      while (j < n && /[0-9A-Za-z_.]/.test(text[j])) {
        if (text[j] === "." && text[j + 1] === ".") break; // a range: `0..n`
        if (!hex && (text[j] === "e" || text[j] === "E") && (text[j + 1] === "+" || text[j + 1] === "-")) j++;
        j++;
      }
      tokens.push({ kind: "num", v: text.slice(i, j), line: at });
      i = j;
      continue;
    }
    const op = OPS.find((o) => text.startsWith(o, i)) ?? c;
    tokens.push({ kind: "op", v: op, line: at });
    i += op.length;
  }
  return { comments, strings, tokens };
}

// ---------------------------------------------------------------------------------------------------------------
// The structure stream: what is left of a token list once names, literals and each language's spelling of the same
// thing are folded away. C++'s `for (int i = 0; i < n; ++i)` and TypeScript's `for (let i = 0; i < n; ++i)` read the
// same, and so does a function whose every name was changed.

const CONTROL = new Set(["if", "else", "for", "while", "do", "return", "break", "continue", "switch", "case", "default",
  "try", "catch", "throw", "goto", "match", "loop", "in", "of", "elif", "except", "raise", "pass", "lambda", "yield", "and", "or", "not"]);
const DROP = new Set([
  // declarations and qualifiers: C++
  "const", "constexpr", "consteval", "static", "inline", "virtual", "override", "final", "auto", "typename", "template",
  "struct", "class", "enum", "union", "public", "private", "protected", "explicit", "mutable", "volatile", "extern",
  "friend", "register", "noexcept", "typedef", "using", "namespace", "std", "unsigned", "signed", "int", "long",
  "short", "double", "float", "bool", "char", "void", "size_t", "int64_t", "int32_t", "uint64_t", "uint32_t",
  "int8_t", "uint8_t", "int16_t", "uint16_t", "new", "delete", "operator", "wxString",
  "wxT", "_", "assert", "wxASSERT", "wxCHECK", "wxCHECK_MSG", "wxFAIL_MSG", "static_cast", "dynamic_cast",
  "const_cast", "reinterpret_cast", "sizeof",
  // TypeScript and JavaScript
  "let", "var", "function", "export", "import", "from", "readonly", "async", "await", "type", "interface", "declare",
  "abstract", "as", "implements", "extends", "satisfies", "keyof", "typeof", "instanceof", "number", "string",
  "boolean", "any", "unknown", "never", "object", "bigint", "symbol", "get", "set",
  // Rust and Python
  "fn", "pub", "mut", "impl", "use", "mod", "crate", "super", "ref", "dyn", "where", "unsafe", "move", "def", "with",
  "is", "global", "nonlocal", "f64", "f32", "i64", "i32", "u64", "u32", "usize", "isize", "u8", "i8", "u16", "i16",
]);
const LITERAL = new Set(["true", "false", "null", "nullptr", "undefined", "None", "True", "False", "NULL"]);
const OP_FOLD = new Map([["===", "=="], ["!==", "!="], ["?.", "."], ["->", "."], ["::", "."], ["->*", "."], ["and", "&&"], ["or", "||"], ["not", "!"]]);
const OP_DROP = new Set([";", ":", "'", "@", "#", "\\", "$", "`"]);

/** The structure stream of a token list: [{v, line}] where every name is `I` and every literal `L`. */
export function structure(tokens) {
  const out = [];
  const push = (v, line) => {
    const last = out[out.length - 1];
    if (v === "I") {
      if (last?.v === "I") return; // `Type name`, `name: Type` (its `:` dropped) and `a.b.c` are one name
      if (last?.v === "." && out[out.length - 2]?.v === "I") { out.pop(); return; }
    }
    out.push({ v, line });
  };
  for (const t of tokens) {
    if (t.kind === "define") continue;
    if (t.kind === "num" || t.kind === "str") { push("L", t.line); continue; }
    if (t.kind === "id") {
      if (CONTROL.has(t.v)) push(OP_FOLD.get(t.v) ?? t.v, t.line);
      else if (LITERAL.has(t.v)) push("L", t.line);
      else if (!DROP.has(t.v)) push("I", t.line);
      continue;
    }
    if (OP_DROP.has(t.v)) continue;
    push(OP_FOLD.get(t.v) ?? t.v, t.line);
  }
  return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Words: a comment's or a string's text, lower-cased, as runs of letters and digits, each with its line.

export const wordsOf = (text) => text.toLowerCase().match(/[a-z0-9]+/g) ?? [];

/** Every comment word of a file, with its line; `null` marks a break (code between two comments). */
function commentWords(comments) {
  const out = [];
  let lastLine = -2;
  for (const c of comments) {
    const lines = c.text.split("\n");
    if (c.line > lastLine + 1) out.push(null);
    lines.forEach((ln, k) => {
      for (const w of wordsOf(ln)) out.push({ w, line: c.line + k });
    });
    lastLine = c.line + lines.length - 1;
  }
  return out;
}

/** The names KiCad's code declares, each {name, line, what}: what is "type", "member" (enum member or macro) or "function". */
export function declarations(tokens) {
  const out = [];
  let enumDepth = -1;
  let depth = 0;
  let expectMember = false;
  for (let k = 0; k < tokens.length; k++) {
    const t = tokens[k];
    const prev = tokens[k - 1];
    const next = tokens[k + 1];
    if (t.kind === "define") { out.push({ name: t.v, line: t.line, what: "member" }); continue; }
    if (t.kind === "op") {
      if (t.v === "{") {
        depth++;
        if (enumDepth === -2) { enumDepth = depth; expectMember = true; }
      } else if (t.v === "}") {
        if (depth === enumDepth) enumDepth = -1;
        depth--;
      } else if (t.v === "," && depth === enumDepth) expectMember = true;
      else if (t.v === ";" && enumDepth === -2) enumDepth = -1;
      continue;
    }
    if (t.kind !== "id") continue;
    if (depth === enumDepth && expectMember) {
      out.push({ name: t.v, line: t.line, what: "member" });
      expectMember = false;
      continue;
    }
    if (["class", "struct", "union", "namespace"].includes(t.v) && next?.kind === "id") {
      out.push({ name: next.v, line: next.line, what: "type" });
      continue;
    }
    if (t.v === "enum") {
      const nameTok = next?.v === "class" || next?.v === "struct" ? tokens[k + 2] : next;
      if (nameTok?.kind === "id") out.push({ name: nameTok.v, line: nameTok.line, what: "type" });
      enumDepth = -2;
      continue;
    }
    if (t.v === "using" && next?.kind === "id" && tokens[k + 2]?.v === "=") {
      out.push({ name: next.v, line: next.line, what: "type" });
      continue;
    }
    if (t.v === "typedef") {
      let e = k + 1;
      while (e < tokens.length && tokens[e].v !== ";" && e < k + 64) e++;
      const last = tokens[e - 1];
      if (last?.kind === "id") out.push({ name: last.v, line: last.line, what: "type" });
      continue;
    }
    // `Type Name(` or `Class::Name(` or `~Name(`: a function declared or defined (a call follows `=`, `(`, `,`, `.`)
    if (next?.v === "(" && prev && (prev.v === "::" || prev.v === "~" || prev.v === "*" || prev.v === "&" || prev.v === ">"
      || (prev.kind === "id" && !["return", "else", "new", "delete", "throw", "case", "sizeof", "co_return", "co_await"].includes(prev.v)))) {
      out.push({ name: t.v, line: t.line, what: "function" });
    }
  }
  return out;
}

/** A name lower-cased with its `_` removed: how KiCad's MEANDER_PLACER_BASE and our meanderPlacerBase are compared. */
export const foldName = (name) => name.toLowerCase().replace(/_/g, "");

/** A name's words: split at `_`, at a lower-to-upper step and between letters and digits. */
export const nameParts = (name) => name.replace(/([a-z0-9])([A-Z])/g, "$1 $2").replace(/([A-Z]+)([A-Z][a-z])/g, "$1 $2")
  .split(/[_\s]+/).filter(Boolean);

/** Whether a declared name is distinctive enough that our code using it is worth a look. */
export function distinctive(d) {
  const folded = foldName(d.name);
  if (nameParts(d.name).length < 2) return false;
  const floor = d.what === "type" ? TYPE_NAME_CHARS : d.what === "member" ? MEMBER_NAME_CHARS : FUNCTION_NAME_CHARS;
  return folded.length >= floor;
}

// ---------------------------------------------------------------------------------------------------------------
// The two trees, read

function walk(dir, base, keep, out) {
  let names;
  try {
    names = readdirSync(dir, { withFileTypes: true });
  } catch {
    return out;
  }
  for (const d of names) {
    if (d.isDirectory()) {
      if (!SKIP_DIRS.has(d.name)) walk(join(dir, d.name), base, keep, out);
    } else if (d.isFile() && keep(d.name)) out.push(posix(relative(base, join(dir, d.name))));
  }
  return out;
}

/** Our code files under `paths` of `root`: git's tracked files when `root` is a work tree, else a walk. */
export function ourFiles(root, paths) {
  let listed = null;
  try {
    const out = execFileSync("git", ["-C", root, "ls-files", "-z", "--", ...(paths.length ? paths : ["."])], { encoding: "utf8", stdio: ["ignore", "pipe", "ignore"] });
    listed = out.split("\0").filter(Boolean);
    if (!listed.length) listed = null;
  } catch {
    listed = null;
  }
  const all = listed ?? (paths.length ? paths : ["."]).flatMap((p) => walk(join(root, p), root, () => true, []));
  return all.filter((p) => OURS_EXT.has(ext(p)) && !SKIP_PREFIXES.some((x) => p.startsWith(x)) && !p.split("/").some((s) => SKIP_DIRS.has(s))).sort();
}

/** Every C/C++ file of the KiCad tree, relative to it. */
export const kicadFiles = (kicad) => walk(kicad, kicad, (name) => KICAD_EXT.has(ext(name)), []).sort();

/** The allowlist document at merge-base(base, HEAD), or null when it did not exist there. */
export function allowAt(root, base, allowPath) {
  const git = (...args) => execFileSync("git", ["-C", root, ...args], { encoding: "utf8", stdio: ["ignore", "pipe", "ignore"] });
  const mb = git("merge-base", base, "HEAD").trim();
  try {
    return JSON.parse(git("show", `${mb}:${posix(relative(root, allowPath))}`));
  } catch {
    return null;
  }
}

/** The files changed since merge-base(base, HEAD) in `root`. */
export function changedSince(root, base) {
  const git = (...args) => execFileSync("git", ["-C", root, ...args], { encoding: "utf8" });
  const mb = git("merge-base", base, "HEAD").trim();
  return git("diff", "--name-only", "--diff-filter=ACMR", mb, "HEAD").split("\n").filter(Boolean);
}

// ---------------------------------------------------------------------------------------------------------------
// The allowlist

export class AllowError extends Error {}

const ALLOW_KEYS = { exclude: "path", identifiers: "name", strings: "text", hits: "ours" };

/** The allowlist document checked: every entry carries its key and a reason; a path is a file, never a pattern. */
export function readAllow(doc, root) {
  if (doc === null || typeof doc !== "object" || Array.isArray(doc)) throw new AllowError("the allowlist is not a JSON object");
  for (const k of Object.keys(doc)) if (k !== "_" && !(k in ALLOW_KEYS)) throw new AllowError(`the allowlist has an unknown key: ${k}`);
  const out = { exclude: new Map(), identifiers: new Map(), strings: new Map(), hits: [] };
  for (const [k, field] of Object.entries(ALLOW_KEYS)) {
    const list = doc[k] ?? [];
    if (!Array.isArray(list)) throw new AllowError(`${k} is not a list`);
    list.forEach((e, i) => {
      if (e === null || typeof e !== "object" || typeof e[field] !== "string" || !e[field].trim()) throw new AllowError(`${k}[${i}] has no ${field}`);
      if (typeof e.reason !== "string" || e.reason.trim().length < 12) throw new AllowError(`${k}[${i}] (${e[field]}) gives no reason`);
      if ((k === "exclude" || k === "hits") && /[*?[\]{}]/.test(e[field])) throw new AllowError(`${k}[${i}] (${e[field]}) is a pattern: name one file`);
      if ((k === "exclude" || k === "hits") && root !== null && !isFile(join(root, e[field]))) throw new AllowError(`${k}[${i}] (${e[field]}) is not a file here`);
      if (k === "exclude" && root !== null && !GENERATED.test(readFileSync(join(root, e.path), "utf8").split("\n").slice(0, 5).join("\n"))) {
        throw new AllowError(`exclude[${i}] (${e.path}) does not say in its first lines that it is generated`);
      }
      if (k === "hits") {
        if (!["comment", "string", "structure", "identifier"].includes(e.kind)) throw new AllowError(`hits[${i}] (${e.ours}) has no kind`);
        if (typeof e.kicad !== "string" || !e.kicad || /[*?[\]{}]/.test(e.kicad)) throw new AllowError(`hits[${i}] (${e.ours}) names no one KiCad file`);
        if (typeof e.text !== "string" || !e.text) throw new AllowError(`hits[${i}] (${e.ours}) gives no text: name the one hit, as the report says it`);
        out.hits.push(e);
      } else if (k === "exclude") out.exclude.set(e.path, e.reason);
      else if (k === "identifiers") out.identifiers.set(foldName(e.name), e.reason);
      else {
        out.strings.set(normString(e.text), e.reason);
        out.strings.set(wordsOf(e.text).join(" "), e.reason); // a word-run hit says the words alone
      }
    });
  }
  return out;
}

const isFile = (p) => {
  try {
    return statSync(p).isFile();
  } catch {
    return false;
  }
};

export const normString = (s) => s.replace(/\s+/g, " ").trim().toLowerCase();

// what a generated file says in its first lines (src/notices.ts: "WRITTEN by scripts/notices.mjs … do not edit")
const GENERATED = /\b(generated|do not edit|written by)\b/i;

// ---------------------------------------------------------------------------------------------------------------
// The detectors

const hashOf = (parts) => parts.join("\u0001");

/** Index every window of `size` items (an item null breaks a window) of each KiCad file: hash → [[file, index]]. */
function indexWindows(perFile, size, key) {
  const index = new Map();
  for (const [file, items] of perFile) {
    for (let s = 0; s + size <= items.length; s++) {
      let ok = true;
      for (let q = s; q < s + size; q++) if (items[q] === null) { ok = false; break; }
      if (!ok) continue;
      const h = hashOf(items.slice(s, s + size).map(key));
      let list = index.get(h);
      if (!list) index.set(h, (list = []));
      if (list.length <= COMMON_KGRAM) list.push([file, s]);
    }
  }
  return index;
}

/**
 * The runs `items` shares with the index: each [ourStart, kicadFile, kicadStart, length in items], the longest
 * diagonal through each matched window. A window KiCad holds more than COMMON_KGRAM times is idiom and never matches.
 */
function sharedRuns(items, size, key, index) {
  const runs = [];
  let open = new Map(); // `${file}\u0000${kicadStart - ourStart}` → run
  for (let s = 0; s + size <= items.length; s++) {
    const next = new Map();
    let ok = true;
    for (let q = s; q < s + size; q++) if (items[q] === null) { ok = false; break; }
    const hits = ok ? index.get(hashOf(items.slice(s, s + size).map(key))) : undefined;
    if (hits && hits.length <= COMMON_KGRAM) {
      for (const [file, ks] of hits) {
        const diag = `${file}\u0000${ks - s}`;
        const run = open.get(diag) ?? { ours: s, file, kicad: ks, windows: 0 };
        run.windows++;
        next.set(diag, run);
      }
    }
    for (const [diag, run] of open) if (!next.has(diag)) runs.push(run);
    open = next;
  }
  runs.push(...open.values());
  // one run per stretch of ours: the longest wins, the ones it covers are dropped
  runs.sort((a, b) => b.windows - a.windows || a.ours - b.ours);
  const kept = [];
  for (const r of runs) {
    const len = r.windows + size - 1;
    if (kept.some((k) => r.ours >= k.ours && r.ours + len <= k.ours + k.len)) continue;
    kept.push({ ...r, len });
  }
  return kept.sort((a, b) => a.ours - b.ours);
}

/**
 * Runs into the same KiCad stretch, clustered: a run joins a cluster when it starts at most STRUCTURE_GAP tokens after
 * the cluster ends on our side and lands within STRUCTURE_SPAN tokens of the cluster's KiCad stretch, in either order.
 * A port changes a token here and there (an overloaded operator becomes a call, a brace a bracket) and moves a
 * statement or swaps two branches, which cuts one long run into several out of order. Each cluster:
 * {ours, end, file, kicad, score}, `score` the tokens of ours its runs cover.
 */
export function chained(runs) {
  const byFile = new Map();
  for (const r of runs) {
    let list = byFile.get(r.file);
    if (!list) byFile.set(r.file, (list = []));
    list.push(r);
  }
  const out = [];
  for (const [file, list] of byFile) {
    list.sort((a, b) => a.ours - b.ours || a.kicad - b.kicad);
    const open = [];
    for (const r of list) {
      const c = open.find((x) => r.ours - x.end <= STRUCTURE_GAP && r.kicad >= x.kmin - STRUCTURE_SPAN && r.kicad + r.len <= x.kmax + STRUCTURE_SPAN);
      if (c) {
        c.runs.push(r);
        c.end = Math.max(c.end, r.ours + r.len);
        c.kmin = Math.min(c.kmin, r.kicad);
        c.kmax = Math.max(c.kmax, r.kicad + r.len);
      } else open.push({ ours: r.ours, end: r.ours + r.len, file, kmin: r.kicad, kmax: r.kicad + r.len, kicad: r.kicad, runs: [r] });
    }
    for (const c of open) {
      const covered = new Set();
      for (const r of c.runs) for (let q = r.ours; q < r.ours + r.len; q++) covered.add(q);
      out.push({ ours: c.ours, end: c.end, file, kicad: c.kmin, score: covered.size });
    }
  }
  return out.sort((a, b) => a.ours - b.ours);
}

/** The KiCad side read once: every index the detectors look things up in. */
export function readKicad(kicad) {
  const files = kicadFiles(kicad);
  const comments = [];
  const strWords = [];
  const strExact = new Map();
  const structs = [];
  const declared = new Map(); // folded name → {name, file, line, what}
  const lines = new Map();
  for (const f of files) {
    const text = readFileSync(join(kicad, f), "utf8");
    const { comments: cs, strings, tokens } = lex(text, "c");
    const cw = commentWords(cs);
    comments.push([f, cw]);
    lines.set(f, { comment: cw, structure: null });
    const sw = [];
    for (const s of strings) {
      const norm = normString(s.text);
      if (norm.length >= STRING_CHARS && !strExact.has(norm)) strExact.set(norm, { file: f, line: s.line });
      sw.push(null, ...wordsOf(s.text).map((w) => ({ w, line: s.line })));
    }
    strWords.push([f, sw]);
    const st = structure(tokens);
    structs.push([f, st]);
    for (const d of declarations(tokens)) {
      if (!distinctive(d)) continue;
      const key = foldName(d.name);
      if (!declared.has(key)) declared.set(key, { ...d, file: f });
    }
  }
  return {
    root: kicad,
    files,
    comments: indexWindows(comments, COMMENT_WORDS, (x) => x.w),
    commentLines: new Map(comments),
    strings: indexWindows(strWords, STRING_WORDS, (x) => x.w),
    stringLines: new Map(strWords),
    strExact,
    structure: indexWindows(structs, STRUCTURE_K, (x) => x.v),
    structureLines: new Map(structs),
    declared,
  };
}

const kinds = (items) => new Set(items.map((x) => x.v)).size;

/** Every hit in one of our files: {kind, ours: {file, line}, kicad: {file, line}, score, text}. */
export function checkFile(K, file, text) {
  const lang = OURS_EXT.get(ext(file)) ?? "js";
  const { comments, strings, tokens } = lex(text, lang);
  const hits = [];
  // (a) comments
  const cw = commentWords(comments);
  for (const r of sharedRuns(cw, COMMENT_WORDS, (x) => x.w, K.comments)) {
    const theirs = K.commentLines.get(r.file);
    hits.push({ kind: "comment", ours: { file, line: cw[r.ours].line }, kicad: { file: r.file, line: theirs[r.kicad].line }, score: r.len,
      text: cw.slice(r.ours, r.ours + r.len).map((x) => x.w).join(" ") });
  }
  // (b) strings: equal whole, or a run of words
  const sw = [];
  for (const s of strings) {
    const norm = normString(s.text);
    const theirs = norm.length >= STRING_CHARS ? K.strExact.get(norm) : undefined;
    if (theirs) hits.push({ kind: "string", ours: { file, line: s.line }, kicad: theirs, score: norm.length, text: norm });
    sw.push(null, ...wordsOf(s.text).map((w) => ({ w, line: s.line })));
  }
  for (const r of sharedRuns(sw, STRING_WORDS, (x) => x.w, K.strings)) {
    const line = sw[r.ours].line;
    const text2 = sw.slice(r.ours, r.ours + r.len).map((x) => x.w).join(" ");
    if (hits.some((h) => h.kind === "string" && h.ours.line === line)) continue;
    hits.push({ kind: "string", ours: { file, line }, kicad: { file: r.file, line: K.stringLines.get(r.file)[r.kicad].line }, score: r.len, text: text2 });
  }
  // (c) structure: runs chained across the small edits a port makes, then judged by their matched length
  const st = structure(tokens);
  for (const c of chained(sharedRuns(st, STRUCTURE_K, (x) => x.v, K.structure))) {
    if (c.score < STRUCTURE_TOKENS) continue;
    const span = st.slice(c.ours, c.end);
    if (kinds(span) < STRUCTURE_KINDS) continue; // a list or a table: shape without logic
    hits.push({ kind: "structure", ours: { file, line: span[0].line }, kicad: { file: c.file, line: K.structureLines.get(c.file)[c.kicad].line },
      score: c.score, text: `lines ${span[0].line}-${span[span.length - 1].line}: ${span.slice(0, 24).map((x) => x.v).join(" ")} …` });
  }
  // (d) identifiers: one hit per name per file, at its first use
  const seen = new Set();
  for (const t of tokens) {
    if (t.kind !== "id") continue;
    const key = foldName(t.v);
    if (seen.has(key)) continue;
    const d = K.declared.get(key);
    if (!d) continue;
    seen.add(key);
    hits.push({ kind: "identifier", ours: { file, line: t.line }, kicad: { file: d.file, line: d.line }, score: key.length, text: `${t.v} ~ ${d.name} (${d.what})` });
  }
  return hits;
}

/** Whether the allowlist names a hit, and why: an identifier or string by its text, any hit by its exact file pair. */
export function allowedBy(allow, h) {
  if (h.kind === "identifier") {
    const name = h.text.split(" ~ ")[0];
    const why = allow.identifiers.get(foldName(name));
    if (why) return why;
  }
  if (h.kind === "string") {
    const why = allow.strings.get(normString(h.text));
    if (why) return why;
  }
  const pair = allow.hits.find((e) => e.kind === h.kind && e.ours === h.ours.file && e.kicad === h.kicad.file && e.text === h.text);
  return pair?.reason ?? null;
}

/**
 * The whole check. `files`: our files to read (relative to `root`); null = every file under `paths`.
 * Returns {kicad, ours: n, kicadFiles: n, hits, allowed, excluded}.
 */
export function run({ kicad, root = ROOT, paths = DEFAULT_PATHS, allow, files = null }) {
  const K = readKicad(kicad);
  const all = ourFiles(root, paths);
  // a file given by name is read whether git tracks it yet or not (a new file of a change), if it is code and here
  const given = files === null ? null : files.map((f) => posix(f).replace(/^(\.\/)+/, ""))
    .filter((f) => OURS_EXT.has(ext(f)) && !SKIP_PREFIXES.some((x) => f.startsWith(x)) && isFile(join(root, f)));
  const wanted = given === null ? all : [...new Set(given)].sort();
  const excluded = wanted.filter((f) => allow.exclude.has(f));
  const hits = [];
  const allowed = [];
  for (const f of wanted) {
    if (allow.exclude.has(f)) continue;
    for (const h of checkFile(K, f, readFileSync(join(root, f), "utf8"))) {
      const why = allowedBy(allow, h);
      if (why) allowed.push({ ...h, reason: why });
      else hits.push(h);
    }
  }
  const order = (a, b) => (a.ours.file < b.ours.file ? -1 : a.ours.file > b.ours.file ? 1 : a.ours.line - b.ours.line);
  return { kicad, ours: wanted.length, kicadFiles: K.files.length, hits: hits.sort(order), allowed: allowed.sort(order), excluded };
}

/** The KiCad tree's tag and commit from typmax-router's kicad.manifest beside (or in) it, or null. */
export function treeVersion(kicad) {
  for (const m of [join(kicad, "..", "kicad.manifest"), join(kicad, "kicad.manifest")]) {
    if (!existsSync(m)) continue;
    const text = readFileSync(m, "utf8");
    const tag = /^tag (\S+)/m.exec(text)?.[1];
    const commit = /^commit (\S+)/m.exec(text)?.[1];
    if (tag || commit) return { tag: tag ?? null, commit: commit ?? null };
  }
  return null;
}

/** The allowlist entries `now` has and `before` had not, each said as `<key> <name>: <reason>`. */
export function addedEntries(before, now) {
  const key = (k, e) => `${k} ${JSON.stringify(e)}`;
  const had = new Set(Object.keys(ALLOW_KEYS).flatMap((k) => (Array.isArray(before?.[k]) ? before[k] : []).map((e) => key(k, e))));
  return Object.entries(ALLOW_KEYS).flatMap(([k, field]) => (Array.isArray(now?.[k]) ? now[k] : [])
    .filter((e) => !had.has(key(k, e))).map((e) => `${k} ${e?.[field]}: ${e?.reason}`));
}

/** One hit as the report says it. */
export const said = (h) => `${h.ours.file}:${h.ours.line} <-> ${h.kicad.file}:${h.kicad.line}  ${h.kind}  score ${h.score}  ${h.text.slice(0, 160)}`;

// ---------------------------------------------------------------------------------------------------------------
// The CLI

export function parseArgs(argv, env = process.env) {
  const o = { kicad: env.KICAD_SRC || null, root: ROOT, paths: [...DEFAULT_PATHS], allow: null, since: null, files: null, json: false };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    const val = () => {
      const v = argv[++i];
      if (v === undefined || v.startsWith("--")) throw new AllowError(`${a} needs a value`);
      return v;
    };
    if (a === "--kicad") o.kicad = val();
    else if (a === "--root") o.root = val();
    else if (a === "--paths") { o.paths = val().split(",").filter(Boolean); o.pathsGiven = true; }
    else if (a === "--allow") o.allow = val();
    else if (a === "--since") o.since = val();
    else if (a === "--files") o.files = val().split(",").filter(Boolean);
    else if (a === "--json") o.json = true;
    else throw new AllowError(`unknown argument: ${a}`);
  }
  if (o.allow === null) o.allow = join(o.root, DEFAULT_ALLOW);
  return o;
}

/** The CLI: its exit code. It writes to `out` and never calls process.exit. */
export function main(argv, env = process.env, out = (s) => process.stdout.write(s)) {
  let o;
  try {
    o = parseArgs(argv, env);
  } catch (e) {
    out(`copy check: ${e.message}\nusage: copy-check.mjs [--kicad <dir>] [--root <dir>] [--paths a,b] [--allow <file>] [--since <base>] [--files a,b] [--json]\n`);
    return 2;
  }
  if (!o.kicad) {
    if (o.json) out(`${JSON.stringify({ skipped: "no KiCad source tree: set KICAD_SRC or pass --kicad <dir>" })}\n`);
    else out("copy check: skipped: no KiCad source tree (set KICAD_SRC or pass --kicad <dir>, e.g. typmax-router's vendor/kicad)\n");
    return 0;
  }
  if (!existsSync(o.kicad) || !statSync(o.kicad).isDirectory()) {
    out(`copy check: cannot run: ${o.kicad} is not a folder\n`);
    return 2;
  }
  let allow;
  let allowDoc;
  try {
    allowDoc = JSON.parse(readFileSync(o.allow, "utf8"));
    allow = readAllow(allowDoc, o.root);
  } catch (e) {
    out(`copy check: cannot run: ${o.allow}: ${e instanceof SyntaxError ? `not JSON (${e.message})` : e.message}\n`);
    return 2;
  }
  let files = o.files;
  let added = [];
  if (o.since !== null) {
    try {
      const changed = changedSince(o.root, o.since);
      files = files === null ? changed : files.filter((f) => changed.includes(f));
      added = addedEntries(allowAt(o.root, o.since, o.allow), allowDoc);
    } catch (e) {
      out(`copy check: cannot run: git: ${e.message.split("\n")[0]}\n`);
      return 2;
    }
  }
  let r;
  try {
    r = run({ kicad: o.kicad, root: o.root, paths: o.paths, allow, files });
  } catch (e) {
    out(`copy check: cannot run: ${e.message.split("\n")[0]}\n`);
    return 2;
  }
  if (r.ours === 0 && (o.files !== null || o.pathsGiven)) {
    out(`copy check: cannot run: no code file of ours matched ${o.files !== null ? `--files ${o.files.join(",")}` : `--paths ${o.paths.join(",")}`}\n`);
    return 2;
  }
  if (r.kicadFiles === 0) {
    out(`copy check: cannot run: ${o.kicad} holds no C or C++ file\n`);
    return 2;
  }
  const version = treeVersion(o.kicad);
  const tree = `${o.kicad}${version ? ` (KiCad ${version.tag ?? "?"}, ${version.commit ?? "?"})` : ""}`;
  if (o.json) {
    out(`${JSON.stringify({ kicad: o.kicad, version, ours: r.ours, kicadFiles: r.kicadFiles, excluded: r.excluded, addedAllowlist: added, hits: r.hits, allowed: r.allowed }, null, 1)}\n`);
  } else {
    for (const h of r.hits) out(`copy check: ${said(h)}\n`);
    for (const h of r.allowed) out(`copy check: allowed: ${said(h)} (${h.reason})\n`);
    for (const a of added) out(`copy check: this change adds allowlist entry ${a}\n`);
    out(`copy check: ${r.hits.length ? `${r.hits.length} hit(s)` : "ok"}: ${r.ours} of our files (${r.excluded.length} excluded as generated) `
      + `against ${r.kicadFiles} KiCad files in ${tree}; ${r.allowed.length} allowlisted\n`);
  }
  return r.hits.length ? 1 : 0;
}

// run as a program, however the path to it was spelled (a symlinked folder included)
const self = (p) => {
  try {
    return realpathSync(p);
  } catch {
    return p;
  }
};
if (process.argv[1] && self(process.argv[1]) === self(fileURLToPath(import.meta.url))) process.exitCode = main(process.argv.slice(2));
