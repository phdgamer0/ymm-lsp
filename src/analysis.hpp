// Symbol extraction and name resolution over the token stream of one document.
#pragma once
#include "library.hpp"
#include "tokenizer.hpp"
#include <string>
#include <vector>

namespace ymm {

enum class SymKind { Function, Class, Method, Field, EnumMember, Variable, Param };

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
};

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
	enum Kind { None, ModuleT, ClassRef, ObjectT, EnumT, FunctionT, ValueT, EnumMemberT, FieldT, LocalSymT, BuiltinFnT, KeywordT } kind = None;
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
};

class Resolver {
public:
	Resolver(const Library &lib, const Doc &doc) : lib(lib), doc(doc) {}
	// Resolve chain (identifiers joined by dots) used at code-token index tokIdx.
	Target resolve(const std::vector<std::string> &chain, int tokIdx, int depth = 0) const;
	// Type (ObjectT) of the value produced by calling `chain(...)`.
	Target callResult(const std::vector<std::string> &chain, int tokIdx, int depth) const;
	// The chain of identifiers ending at code token idx, e.g. [Raylib, Vector2, add]; stops at anything else.
	std::vector<std::string> chainEndingAt(int idx) const;
	// Callable view of a target (nullptr if it is not callable); fills storage for local functions.
	const Callable *callable(const Target &t, Callable &storage) const;
	// Library modules visible at the offset (by import statements).
	std::vector<const Module *> importedModules(int offset) const;

private:
	Target member(const Target &base, const std::string &name) const;
	const Module *moduleFor(const std::string &name) const;
	Target typeOfVariable(const std::string &name, int tokIdx, int depth) const;
	const Library &lib;
	const Doc &doc;
};

} // namespace ymm
