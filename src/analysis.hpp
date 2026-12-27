// Symbol extraction and name resolution over the token stream of one document.
#pragma once
#include "library.hpp"
#include "tokenizer.hpp"
#include <string>
#include <vector>

namespace ymm {

enum class SymKind { Function, Class, Method, Field, EnumMember, Variable, Param, TypeName }; // TypeName: `define type Name[P] = ...`

struct Sym {
	SymKind kind;
	std::string name;
	std::string detail;            // definition line / signature text
	int line, col, endCol;          // name token (0-based, bytes)
	int rangeStartLine, rangeEndLine, rangeEndCol; // the whole definition
	int owner = -1;                 // enclosing function (locals, params) or class (methods, fields); -1 = top level
	int bodyOpen = -1, bodyClose = -1; // token indices (into Doc::code) of the braces, for functions and classes
	std::vector<std::string> params; // function / method: parameter names (variadics as "*name")
	std::vector<std::string> paramText; // parameter source text, e.g. "@x", "n = 3"
	std::string parent;             // classes: the inherited class
	bool isEnum = false;
	bool isPrivate = false;         // top level of a `#module` file, after a `#private:` line
};

// Parameters of a function defined in the file, or of a builtin from its signature text
Callable symCallable(const Sym &s);
Callable builtinCallable(const BuiltinFn &b, int argc = -1);
// every overload of a built-in function (range(stop), range(start, stop), ...), with parameter names, types and defaults
std::vector<Callable> builtinOverloads(const BuiltinFn &b);

struct Import {
	std::string module;            // module name, or file path when isFile
	bool isFile = false, star = false;
	std::vector<std::string> names;
	int line, col, endCol;         // location of the module token
	int owner = -1;                // function the import sits in, -1 = whole file
};

struct Doc {
	std::string uri, path, text;
	int version = 0;
	bool strict = false; // `#mode=strict` at the top of the file
	bool isModule = false; // `#module [name]` in the head: the file is imported, never run
	std::string moduleName; // the name after `#module` (empty: the file name)
	std::vector<Token> all;  // with comments
	std::vector<Token> code; // without comments
	std::vector<Sym> syms;
	std::vector<Import> imports;
	std::vector<int> lineStarts;

	void update(const std::string &newText); // retokenize and re-analyze
	int toOffset(int line, int utf16col) const; // LSP position -> byte offset
	int lineLength(int line) const;
	int utf16Col(int line, int byteCol) const; // byte column -> LSP column
	std::string lineText(int line) const;
	// index into `code` of the last token starting before `offset` (-1 if none)
	int tokenBefore(int offset) const;
	// token of any kind (string, comment too) containing offset; -1 if none
	int allTokenAt(int offset) const;
	// innermost function sym containing the offset, -1 if none; innermost class likewise
	int enclosingFunction(int offset) const;
	int enclosingClass(int offset) const;
	const Sym *findTop(SymKind k, const std::string &name) const; // top-level function/class/variable
	int findClass(const std::string &name) const;
};

// What a chain such as `Raylib.Vector2.add` stands for.
struct Target {
	enum Kind { None, ModuleT, ClassRef, ObjectT, EnumT, FunctionT, ValueT, EnumMemberT, FieldT, LocalSymT, BuiltinFnT, KeywordT, PrimT, BuiltinMethodT } kind = None;
	// BuiltinMethodT: method `name` of a built-in value of type `recv` ("set[int]")
	// PrimT: a value of a plain type (int, float, str, bool, list[Vector2], ...) named in `name`
	const Module *mod = nullptr;
	const ClassDef *cls = nullptr;   // library class (ClassRef / ObjectT)
	const EnumDef *en = nullptr;
	const Callable *fn = nullptr;    // FunctionT: function, method, static, constructor
	const ValueDef *val = nullptr;
	const BuiltinFn *builtin = nullptr;
	int localClass = -1;             // local class (ClassRef / ObjectT)
	int localSym = -1;
	std::string name, qualifier, text, doc; // text: signature for hover
	bool ctor = false;               // FunctionT is a constructor call
	std::string recv;
};

class Resolver {
	bool exact_ = false;

public:
	Resolver(const Library &lib, const Doc &doc) : lib(lib), doc(doc) {}
	// Exact mode (for diagnostics): a type only when it is certain: literals, annotations, declared return types,
	// constructors, library signatures, variables whose every assignment has the same type; whole expressions only.
	void setExact(bool on) { exact_ = on; }
	// The arguments between the brackets at open and close: [first, last] code-token ranges (vectors <a, b> kept whole)
	std::vector<std::pair<int, int>> splitArgs(int open, int close) const;
	// A variable's type in exact mode
	Target certainVarType(const std::string &name, int useIdx, int depth) const;
	// Resolve chain (identifiers joined by dots) used at code-token index tokIdx.
	Target resolve(const std::vector<std::string> &chain, int tokIdx, int depth = 0) const;
	// Type (ObjectT) of the value produced by calling `chain(...)`.
	Target callResult(const std::vector<std::string> &chain, int tokIdx, int depth) const;
	// The chain of identifiers ending at code token idx, e.g. [Raylib, Vector2, add]; stops at anything else.
	std::vector<std::string> chainEndingAt(int idx) const;
	// Callable view of a target (nullptr if it is not callable); fills storage for local functions.
	const Callable *callable(const Target &t, Callable &storage, int argc = -1) const;
	// Library modules visible at the offset (by import statements).
	std::vector<const Module *> importedModules(int offset) const;
	// Type of the expression in code tokens [start, end] (end < 0: up to the end of the expression).
	Target exprType(int start, int end = -1, int depth = 0) const;
	// Type named by a type text: "Window", "Raylib.Window", "list[Vector2]", "int", "Color | None"; null-safe module
	Target typeFromText(const std::string &text, const Module *ctx) const;
	// Short name of a type for display ("Window", "list[int]"); empty when unknown
	std::string typeName(const Target &t) const;
	// The type written at token k (`int`, `Module.Cls`, `list[int]`, `A | B | None`, `function[(int) -> int]`, `list()[int]`) as
	// normalised text; `end` gets the index of its last token. A default `(3)` after a type is skipped, not part of the text.
	std::string typeTextAt(int k, int &end) const;
	// Type a variable has inside an `if x is T:` block (no `as`) or as the name bound by `... is T as name`; None when not narrowed
	Target narrowedAt(const std::string &name, int tokIdx) const;
	// Last token index of the expression starting at start; first token of the postfix expression ending at idx
	int exprEnd(int start) const;
	int exprStartBefore(int idx) const;
	// Index of the bracket matching the one at idx (forward for ( [ {, backward for ) ] }); -1 if none
	int matching(int idx) const;
	// What the callee name at idx (an identifier before "(") stands for, also after calls: a.b().c
	Target calleeAt(int idx) const;
	// Type of one element of a container type (list[T], set[T], dict[K, V] keys, str, range, vector)
	Target elemType(const Target &container) const;
	// Type of field `name` of a class defined in the file: `let self.name: T` or `let self.name = expr` in its methods
	Target fieldType(int cls, const std::string &name, int depth) const;
	// Every type a variable holds in its scope: the declaration and each later `name = expr`, as "int | bool";
	// "NoType" when none is known
	std::string typeUnion(int nameIdx) const;
	// What a function defined in the file returns: its returned types joined with " | ", "None" without a
	// `return value`, "self" for a constructor
	std::string returnType(int sym) const;
	// Returned types of the body between the braces at open and close (nested functions skipped)
	std::string bodyReturnType(int open, int close) const;
	// "function(x: int, y) -> int"
	std::string functionTypeName(const Callable &c, const std::string &ret) const;
	// Arithmetic between two types (int + float -> float, vector * int -> vector, str + str -> str, ...)
	Target binaryType(const Target &a, const std::string &op, const Target &b) const;
	static bool isArithmetic(const Token &t);
	// Last token of the operand (unary, primary, .name, calls, indexes) that starts at start
	int operandEnd(int start, int end) const;
	// Built-in methods: the kind of a value type ("list[int]" -> "list"), the overloads named `name`, an overload's
	// view with the receiver's types filled in, and its result type
	static std::string valueKind(const std::string &type);
	std::vector<const BuiltinMethod *> methodOverloads(const std::string &recvType, const std::string &name) const;
	const std::vector<BuiltinMethod> *builtinMethodsOf(const std::string &recvType) const { return lib.builtinMethods(valueKind(recvType)); }
	Callable methodCallable(const BuiltinMethod &m, const std::string &recvType) const;
	std::string methodResult(const BuiltinMethod &m, const std::string &recvType) const;
	// The type a call of `callee` produces
	Target callOf(const Target &callee, int depth, int argc = -1) const;

private:
	Target member(const Target &base, const std::string &name) const;
	const Module *moduleFor(const std::string &name) const;
public:
	Target typeOfVariable(const std::string &name, int tokIdx, int depth) const;

private:
	const Library &lib;
	const Doc &doc;
};

} // namespace ymm
