//===-- TMS9900AsmParser.cpp - Parse TMS9900 assembly to MCInst ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/TMS9900MCTargetDesc.h"
#include "TMS9900Xas99Normalizer.h"
#include "TargetInfo/TMS9900TargetInfo.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/MC/MCAsmMacro.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCInstBuilder.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCParser/MCAsmLexer.h"
#include "llvm/MC/MCParser/MCParsedAsmOperand.h"
#include "llvm/MC/MCParser/MCTargetAsmParser.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCSymbol.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/StringSaver.h"
#include <array>

using namespace llvm;

#define DEBUG_TYPE "tms9900-asm-parser"

namespace {

/// TMS9900Operand - Instances of this class represent a parsed TMS9900
/// machine instruction operand.
class TMS9900Operand : public MCParsedAsmOperand {
public:
  enum KindTy {
    k_Tok,        // Token (mnemonic)
    k_Reg,        // Register (R0-R15)
    k_Imm,        // Immediate value
    k_Mem,        // Memory: @symbol or @offset(Rn)
    k_IndReg,     // Indirect: *Rn
    k_PostIndReg  // Post-increment: *Rn+
  };

private:
  KindTy Kind;
  SMLoc StartLoc, EndLoc;

  struct MemOp {
    unsigned RegNum;
    const MCExpr *Offset;
  };

  union {
    StringRef Tok;
    unsigned RegNum;
    const MCExpr *Imm;
    MemOp Mem;
  };

public:
  TMS9900Operand(KindTy K, SMLoc S, SMLoc E) : Kind(K), StartLoc(S), EndLoc(E) {}

  // Token operand
  static std::unique_ptr<TMS9900Operand> createToken(StringRef Str, SMLoc S) {
    auto Op = std::make_unique<TMS9900Operand>(k_Tok, S, S);
    Op->Tok = Str;
    return Op;
  }

  // Register operand
  static std::unique_ptr<TMS9900Operand> createReg(unsigned RegNum, SMLoc S,
                                                    SMLoc E) {
    auto Op = std::make_unique<TMS9900Operand>(k_Reg, S, E);
    Op->RegNum = RegNum;
    return Op;
  }

  // Immediate operand
  static std::unique_ptr<TMS9900Operand> createImm(const MCExpr *Val, SMLoc S,
                                                    SMLoc E) {
    auto Op = std::make_unique<TMS9900Operand>(k_Imm, S, E);
    Op->Imm = Val;
    return Op;
  }

  // Memory operand (@symbol or @offset(Rn))
  static std::unique_ptr<TMS9900Operand> createMem(unsigned RegNum,
                                                    const MCExpr *Offset,
                                                    SMLoc S, SMLoc E) {
    auto Op = std::make_unique<TMS9900Operand>(k_Mem, S, E);
    Op->Mem.RegNum = RegNum;
    Op->Mem.Offset = Offset;
    return Op;
  }

  // Indirect register operand (*Rn)
  static std::unique_ptr<TMS9900Operand> createIndReg(unsigned RegNum, SMLoc S,
                                                       SMLoc E) {
    auto Op = std::make_unique<TMS9900Operand>(k_IndReg, S, E);
    Op->RegNum = RegNum;
    return Op;
  }

  // Post-increment indirect operand (*Rn+)
  static std::unique_ptr<TMS9900Operand> createPostIndReg(unsigned RegNum,
                                                           SMLoc S, SMLoc E) {
    auto Op = std::make_unique<TMS9900Operand>(k_PostIndReg, S, E);
    Op->RegNum = RegNum;
    return Op;
  }

  // Accessors
  bool isToken() const override { return Kind == k_Tok; }
  bool isReg() const override { return Kind == k_Reg; }
  bool isImm() const override { return Kind == k_Imm; }
  bool isMem() const override { return Kind == k_Mem; }
  bool isIndReg() const { return Kind == k_IndReg; }
  bool isPostIndReg() const { return Kind == k_PostIndReg; }

  StringRef getToken() const {
    assert(Kind == k_Tok && "Invalid access!");
    return Tok;
  }

  MCRegister getReg() const override {
    assert((Kind == k_Reg || Kind == k_IndReg || Kind == k_PostIndReg) &&
           "Invalid access!");
    return RegNum;
  }

  // Type checking methods required by TableGen-generated code
  bool isTMS9900Imm() const { return Kind == k_Imm; }
  bool isTMS9900Imm4() const {
    if (Kind != k_Imm)
      return false;
    int64_t Value;
    if (!Imm->evaluateAsAbsolute(Value))
      return false;
    return isUInt<4>(Value);
  }
  bool isTMS9900CRUCount() const {
    if (Kind != k_Imm)
      return false;
    int64_t Value;
    if (!Imm->evaluateAsAbsolute(Value))
      return false;
    return isUInt<4>(Value);
  }
  bool isTMS9900CRUDisp() const {
    if (Kind != k_Imm)
      return false;
    int64_t Value;
    if (!Imm->evaluateAsAbsolute(Value))
      return true;
    return isInt<8>(Value);
  }
  bool isTMS9900Mem() const { return Kind == k_Mem; }
  bool isTMS9900IndReg() const { return Kind == k_IndReg; }
  bool isTMS9900PostIndReg() const { return Kind == k_PostIndReg; }
  bool isTMS9900BrTarget() const { return Kind == k_Imm; }

  const MCExpr *getImm() const {
    assert(Kind == k_Imm && "Invalid access!");
    return Imm;
  }

  unsigned getMemReg() const {
    assert(Kind == k_Mem && "Invalid access!");
    return Mem.RegNum;
  }

  const MCExpr *getMemOffset() const {
    assert(Kind == k_Mem && "Invalid access!");
    return Mem.Offset;
  }

  SMLoc getStartLoc() const override { return StartLoc; }
  SMLoc getEndLoc() const override { return EndLoc; }

  void print(raw_ostream &OS) const override {
    switch (Kind) {
    case k_Tok:
      OS << "Token: " << Tok;
      break;
    case k_Reg:
      OS << "Reg: " << RegNum;
      break;
    case k_Imm:
      OS << "Imm: " << *Imm;
      break;
    case k_Mem:
      OS << "Mem: @";
      if (Mem.Offset)
        OS << *Mem.Offset;
      if (Mem.RegNum)
        OS << "(R" << Mem.RegNum << ")";
      break;
    case k_IndReg:
      OS << "IndReg: *R" << RegNum;
      break;
    case k_PostIndReg:
      OS << "PostIndReg: *R" << RegNum << "+";
      break;
    }
  }

  // Add operands to MCInst
  void addRegOperands(MCInst &Inst, unsigned N) const {
    assert(N == 1 && "Invalid number of operands!");
    Inst.addOperand(MCOperand::createReg(getReg()));
  }

  void addExprOperand(MCInst &Inst, const MCExpr *Expr) const {
    // Add as immediate when possible
    if (!Expr)
      Inst.addOperand(MCOperand::createImm(0));
    else if (const MCConstantExpr *CE = dyn_cast<MCConstantExpr>(Expr))
      Inst.addOperand(MCOperand::createImm(CE->getValue()));
    else
      Inst.addOperand(MCOperand::createExpr(Expr));
  }

  void addImmOperands(MCInst &Inst, unsigned N) const {
    assert(N == 1 && "Invalid number of operands!");
    addExprOperand(Inst, getImm());
  }

  void addMemOperands(MCInst &Inst, unsigned N) const {
    assert(N == 2 && "Invalid number of operands!");
    Inst.addOperand(MCOperand::createReg(getMemReg()));
    addExprOperand(Inst, getMemOffset());
  }

  void addIndRegOperands(MCInst &Inst, unsigned N) const {
    assert(N == 1 && "Invalid number of operands!");
    Inst.addOperand(MCOperand::createReg(getReg()));
  }

  void addPostIndRegOperands(MCInst &Inst, unsigned N) const {
    assert(N == 1 && "Invalid number of operands!");
    Inst.addOperand(MCOperand::createReg(getReg()));
  }

  void addBrTargetOperands(MCInst &Inst, unsigned N) const {
    assert(N == 1 && "Invalid number of operands!");
    if (Kind == k_Imm)
      Inst.addOperand(MCOperand::createExpr(getImm()));
    else
      llvm_unreachable("Invalid branch target operand kind");
  }
};

class TMS9900AsmParser : public MCTargetAsmParser {
public:
  // Custom match result for invalid immediate
  enum TMS9900MatchResultTy {
    Match_InvalidImm = FIRST_TARGET_MATCH_RESULT_TY,
  };

private:
  const MCSubtargetInfo &STI;
  MCAsmParser &Parser;
  const MCRegisterInfo *MRI;
  BumpPtrAllocator Allocator;
  StringSaver Saver{Allocator};

  struct XasLocalLabelState {
    unsigned Defined = 0;
    SmallVector<MCSymbol *, 4> Symbols;
  };
  StringMap<XasLocalLabelState> XasLocalLabels;
  StringMap<MCRegister> XasRegisterAliases;
  StringMap<unsigned> XasXops;

  bool matchAndEmitInstruction(SMLoc IDLoc, unsigned &Opcode,
                               OperandVector &Operands, MCStreamer &Out,
                               uint64_t &ErrorInfo,
                               bool MatchingInlineAsm) override;

  bool parseRegister(MCRegister &Reg, SMLoc &StartLoc, SMLoc &EndLoc) override;
  ParseStatus tryParseRegister(MCRegister &Reg, SMLoc &StartLoc,
                               SMLoc &EndLoc) override;
  bool parsePrimaryExpr(const MCExpr *&Res, SMLoc &EndLoc) override;
  void doBeforeLabelEmit(MCSymbol *Symbol, SMLoc IDLoc) override;
  void onLabelParsed(MCSymbol *Symbol) override;
  void onBeginOfFile() override {
    if (isXas99Dialect())
      normalizeXas99SourceBuffer(Parser);
  }
  bool starIsStartOfStatement() override { return isXas99Dialect(); }
  bool exclaimIsStartOfStatement() override { return isXas99Dialect(); }
  bool isTokenStartOfTrailingComment(const AsmToken &Token) override;
  MCAsmMacro *lookupTargetMacro(StringRef Name) override;

  bool parseInstruction(ParseInstructionInfo &Info, StringRef Name,
                        SMLoc NameLoc, OperandVector &Operands) override;

  ParseStatus parseDirective(AsmToken DirectiveID) override;

  // Custom operand parsing
  ParseStatus parseOperand(OperandVector &Operands, StringRef Mnemonic,
                           unsigned OperandIndex);
  ParseStatus parseMemOperand(OperandVector &Operands);
  ParseStatus parseIndirectOperand(OperandVector &Operands);
  ParseStatus parsePostIndirectOperand(OperandVector &Operands);
  ParseStatus parseBranchTarget(OperandVector &Operands);

  // Helper methods
  MCRegister getRegisterByNumber(unsigned Number) const;
  bool operandAllowsRegister(StringRef Mnemonic, unsigned OperandIndex) const;
  bool parseRegisterName(MCRegister &RegNo);
  bool parseXasRegisterValue(MCRegister &RegNo);
  ParseStatus tryParseRegisterOperand(MCRegister &RegNo, SMLoc &StartLoc,
                                      SMLoc &EndLoc);
  bool parseExpression(const MCExpr *&Expr);
  bool isXas99Dialect() const;

  // xas99 directive handlers
  bool parseDirectiveDATA(bool AlignData = true);
  bool parseDirectiveBYTE();
  bool parseDirectiveTEXT();
  bool parseDirectiveSTRI();
  bool parseDirectiveFLOA();
  bool parseDirectiveBSS();
  bool parseDirectiveBES();
  bool parseDirectiveEVEN();
  bool parseDirectiveDEF();
  bool parseDirectiveREF();
  bool parseDirectiveAORG();
  bool parseDirectiveEQU(SMLoc NameLoc);
  bool parseDirectiveREQU(SMLoc NameLoc);
  bool parseDirectiveEND();
  bool parseDirectiveIDT();
  bool parseDirectiveCOPY();
  bool parseDirectiveBCOPY();
  bool parseDirectiveDXOP();
  bool parseDirectiveDEFM(SMLoc DirectiveLoc);
  bool parseIgnoredDirective();

  bool parseXasLocalLabel(ParseInstructionInfo &Info, SMLoc LabelLoc,
                          OperandVector &Operands);
  MCSymbol *getXasLocalLabel(StringRef Name, unsigned Index);
  bool parseXasLocalReference(const MCExpr *&Res, SMLoc &EndLoc);

  StringRef canonicalizeSymbolName(StringRef Name);
  bool isXasLabelField(SMLoc NameLoc) const;
  bool consumeXasTrailingComment();
  bool parseStringLiteral(std::string &Data);
  bool parseXasTextValue(std::string &Data);
  bool expectEndOfStatement(StringRef Directive);

  // Helper to check if a name is a known instruction mnemonic or directive
  bool isKnownMnemonic(StringRef Name) const;
  bool isKnownDirective(StringRef Name) const;

  unsigned validateTargetOperandClass(MCParsedAsmOperand &Op,
                                      unsigned Kind) override;

// Auto-generated instruction matching functions
#define GET_ASSEMBLER_HEADER
#include "TMS9900GenAsmMatcher.inc"

public:
  TMS9900AsmParser(const MCSubtargetInfo &STI, MCAsmParser &Parser,
                    const MCInstrInfo &MII, const MCTargetOptions &Options)
      : MCTargetAsmParser(Options, STI, MII), STI(STI), Parser(Parser) {
    MCAsmParserExtension::Initialize(Parser);
    MRI = getContext().getRegisterInfo();
    setAvailableFeatures(ComputeAvailableFeatures(STI.getFeatureBits()));
    if (isXas99Dialect()) {
      Parser.getLexer().setLexMasmStrings(true);
      Parser.getLexer().setLexHLASMIntegers(true);
    }
  }
};

} // end anonymous namespace

#define GET_REGISTER_MATCHER
#define GET_MATCHER_IMPLEMENTATION
#include "TMS9900GenAsmMatcher.inc"

bool TMS9900AsmParser::isXas99Dialect() const {
  return Parser.getAssemblerDialect() == AD_XAS99;
}

bool TMS9900AsmParser::isTokenStartOfTrailingComment(
    const AsmToken &Token) {
  if (!isXas99Dialect())
    return false;

  SourceMgr &SM = Parser.getSourceManager();
  unsigned BufferID = SM.FindBufferContainingLoc(Token.getLoc());
  if (!BufferID)
    return false;

  const char *BufferStart =
      SM.getMemoryBuffer(BufferID)->getBufferStart();
  const char *Comment = Token.getLoc().getPointer();
  unsigned Spaces = 0;
  while (Comment != BufferStart) {
    char Previous = Comment[-1];
    if (Previous == '\t')
      return true;
    if (Previous != ' ')
      break;
    ++Spaces;
    --Comment;
  }
  return Spaces >= 2;
}

MCAsmMacro *TMS9900AsmParser::lookupTargetMacro(StringRef Name) {
  if (!isXas99Dialect())
    return nullptr;
  return getContext().lookupMacro(Name.upper());
}

bool TMS9900AsmParser::consumeXasTrailingComment() {
  if (!isTokenStartOfTrailingComment(Parser.getTok()))
    return false;
  while (Parser.getTok().isNot(AsmToken::EndOfStatement) &&
         Parser.getTok().isNot(AsmToken::Eof))
    Parser.Lex();
  return true;
}

StringRef TMS9900AsmParser::canonicalizeSymbolName(StringRef Name) {
  return isXas99Dialect() ? Saver.save(Name.upper()) : Name;
}

bool TMS9900AsmParser::isXasLabelField(SMLoc NameLoc) const {
  if (!isXas99Dialect())
    return false;

  SourceMgr &SM = Parser.getSourceManager();
  unsigned BufferID = SM.FindBufferContainingLoc(NameLoc);
  if (!BufferID)
    return false;
  const MemoryBuffer *Buffer = SM.getMemoryBuffer(BufferID);
  // Generic macro expansion omits the leading whitespace before the first
  // token, so its synthetic buffer cannot preserve xas99 field position.
  if (Buffer->getBufferIdentifier() == "<instantiation>")
    return false;
  const char *BufferStart = Buffer->getBufferStart();
  const char *Name = NameLoc.getPointer();
  return Name == BufferStart || Name[-1] == '\n' || Name[-1] == '\r';
}

bool TMS9900AsmParser::parsePrimaryExpr(const MCExpr *&Res, SMLoc &EndLoc) {
  if (Parser.getTok().is(AsmToken::String)) {
    SMLoc StartLoc = Parser.getTok().getLoc();
    std::string Data;
    if (parseStringLiteral(Data))
      return true;
    if (Data.size() > 2)
      return Error(StartLoc,
                   "string constant must contain at most two bytes");

    uint16_t Value = 0;
    for (unsigned char C : Data)
      Value = (Value << 8) | C;
    Res = MCConstantExpr::create(Value, getContext());
    EndLoc = Parser.getTok().getLoc();
    return false;
  }

  if (isXas99Dialect() &&
      (Parser.getTok().is(AsmToken::Exclaim) ||
       (Parser.getTok().is(AsmToken::Minus) &&
        Parser.getLexer().peekTok().is(AsmToken::Exclaim))))
    return parseXasLocalReference(Res, EndLoc);

  if (Parser.getTok().is(AsmToken::Greater)) {
    if (parseExpression(Res))
      return true;
    EndLoc = Parser.getTok().getLoc();
    return false;
  }

  if (isXas99Dialect() && Parser.getTok().is(AsmToken::Colon)) {
    SMLoc StartLoc = Parser.getTok().getLoc();
    Parser.Lex();
    if (Parser.getTok().isNot(AsmToken::Integer))
      return Error(StartLoc, "expected binary digits after ':'");

    StringRef Digits = Parser.getTok().getString();
    uint64_t Value;
    if (Digits.empty() || Digits.getAsInteger(2, Value))
      return Error(StartLoc, "invalid binary integer literal");
    EndLoc = Parser.getTok().getEndLoc();
    Parser.Lex();
    Res = MCConstantExpr::create(Value, getContext());
    return false;
  }

  if (!isXas99Dialect())
    return getParser().parsePrimaryExpr(Res, EndLoc, nullptr);

  if (Parser.getTok().isNot(AsmToken::Identifier))
    return getParser().parsePrimaryExpr(Res, EndLoc, nullptr);

  MCRegister RegNo;
  if (parseRegisterName(RegNo)) {
    Res = MCConstantExpr::create(MRI->getEncodingValue(RegNo), getContext());
    EndLoc = Parser.getTok().getEndLoc();
    Parser.Lex();
    return false;
  }

  StringRef Name = canonicalizeSymbolName(Parser.getTok().getIdentifier());
  MCSymbol *Sym = getContext().getOrCreateSymbol(Name);
  Res = MCSymbolRefExpr::create(Sym, MCSymbolRefExpr::VK_None, getContext());
  EndLoc = Parser.getTok().getEndLoc();
  Parser.Lex();
  return false;
}

MCSymbol *TMS9900AsmParser::getXasLocalLabel(StringRef Name, unsigned Index) {
  XasLocalLabelState &State = XasLocalLabels[Name];
  while (State.Symbols.size() < Index)
    State.Symbols.push_back(getContext().createTempSymbol());
  return State.Symbols[Index - 1];
}

bool TMS9900AsmParser::parseXasLocalReference(const MCExpr *&Res,
                                               SMLoc &EndLoc) {
  bool Backward = Parser.getTok().is(AsmToken::Minus);
  SMLoc StartLoc = Parser.getTok().getLoc();
  if (Backward)
    Parser.Lex();

  unsigned Distance = 0;
  while (Parser.getTok().is(AsmToken::Exclaim)) {
    ++Distance;
    Parser.Lex();
  }
  assert(Distance && "local reference must contain an exclamation mark");

  StringRef Name;
  if (Parser.getTok().is(AsmToken::Identifier)) {
    Name = canonicalizeSymbolName(Parser.getTok().getIdentifier());
    EndLoc = Parser.getTok().getEndLoc();
    Parser.Lex();
  } else {
    EndLoc = Parser.getTok().getLoc();
  }

  XasLocalLabelState &State = XasLocalLabels[Name];
  unsigned Index;
  if (Backward) {
    if (Distance > State.Defined)
      return Error(StartLoc, "xas99 backward local label is undefined");
    Index = State.Defined - Distance + 1;
  } else {
    Index = State.Defined + Distance;
  }

  Res = MCSymbolRefExpr::create(getXasLocalLabel(Name, Index),
                                MCSymbolRefExpr::VK_None, getContext());
  return false;
}

bool TMS9900AsmParser::parseStringLiteral(std::string &Data) {
  if (Parser.getTok().isNot(AsmToken::String))
    return Error(Parser.getTok().getLoc(), "expected string");

  StringRef Token = Parser.getTok().getString();
  if (Token.starts_with("\""))
    return Parser.parseEscapedString(Data);

  StringRef Contents = Parser.getTok().getStringContents();
  Data.clear();
  for (size_t I = 0; I < Contents.size(); ++I) {
    if (Contents[I] == '\'' && I + 1 < Contents.size() &&
        Contents[I + 1] == '\'')
      ++I;
    Data.push_back(Contents[I]);
  }
  if (Data.empty())
    Data.push_back('\0');
  Parser.Lex();
  return false;
}

bool TMS9900AsmParser::parseXasTextValue(std::string &Data) {
  if (Parser.getTok().is(AsmToken::String))
    return parseStringLiteral(Data);

  SMLoc StartLoc = Parser.getTok().getLoc();
  bool CombinedMinusGreater = Parser.getTok().is(AsmToken::MinusGreater);
  bool NegateLast =
      CombinedMinusGreater || Parser.getTok().is(AsmToken::Minus);
  if (NegateLast)
    Parser.Lex();
  if (!CombinedMinusGreater && Parser.getTok().isNot(AsmToken::Greater))
    return Error(StartLoc, "expected string or hexadecimal byte string");
  if (!CombinedMinusGreater)
    Parser.Lex();

  SmallString<64> Hex;
  while (Parser.getTok().is(AsmToken::Integer) ||
         Parser.getTok().is(AsmToken::BigNum) ||
         Parser.getTok().is(AsmToken::Identifier)) {
    StringRef Part = Parser.getTok().getString();
    if (!llvm::all_of(Part, [](char C) { return isHexDigit(C); }))
      break;
    Hex += Part;
    Parser.Lex();
  }
  if (Hex.empty())
    return Error(StartLoc, "expected hexadecimal digits after '>'");
  if (Hex.size() % 2)
    Hex.push_back('0');

  Data.clear();
  Data.reserve(Hex.size() / 2);
  for (size_t I = 0; I < Hex.size(); I += 2) {
    uint8_t Byte = static_cast<uint8_t>(hexDigitValue(Hex[I]) * 16 +
                                        hexDigitValue(Hex[I + 1]));
    Data.push_back(static_cast<char>(Byte));
  }
  if (NegateLast)
    Data.back() = static_cast<char>(0U - static_cast<uint8_t>(Data.back()));
  return false;
}

bool TMS9900AsmParser::expectEndOfStatement(StringRef Directive) {
  consumeXasTrailingComment();
  if (Parser.getTok().is(AsmToken::EndOfStatement) ||
      Parser.getTok().is(AsmToken::Eof))
    return false;
  return Error(Parser.getTok().getLoc(),
               "unexpected token in " + Directive + " directive");
}

void TMS9900AsmParser::onLabelParsed(MCSymbol *Symbol) {
  if (!isXas99Dialect())
    return;

  StringRef CanonicalName = canonicalizeSymbolName(Symbol->getName());
  if (CanonicalName == Symbol->getName())
    return;

  MCSymbol *Canonical = getContext().getOrCreateSymbol(CanonicalName);
  if (!Canonical->isUndefined()) {
    Error(Parser.getTok().getLoc(),
          "symbol is already defined with different capitalization");
    return;
  }

  getStreamer().emitAssignment(
      Canonical, MCSymbolRefExpr::create(Symbol, MCSymbolRefExpr::VK_None,
                                        getContext()));
}

void TMS9900AsmParser::doBeforeLabelEmit(MCSymbol *Symbol, SMLoc IDLoc) {
  if (Parser.getTok().isNot(AsmToken::Identifier))
    return;

  StringRef Next = Parser.getTok().getIdentifier();
  if (isKnownMnemonic(Next) || Next.equals_insensitive("DATA"))
    getStreamer().emitValueToAlignment(Align(2));
}

bool TMS9900AsmParser::isKnownDirective(StringRef Name) const {
  return Name.equals_insensitive("DATA") ||
         Name.equals_insensitive("BYTE") ||
         Name.equals_insensitive("TEXT") ||
         Name.equals_insensitive("STRI") ||
         Name.equals_insensitive("FLOA") ||
         Name.equals_insensitive("BSS") ||
         Name.equals_insensitive("BES") ||
         Name.equals_insensitive("EVEN") ||
         Name.equals_insensitive("DEF") ||
         Name.equals_insensitive("REF") ||
         Name.equals_insensitive("AORG") ||
         Name.equals_insensitive("EQU") ||
         Name.equals_insensitive("REQU") ||
         Name.equals_insensitive("END") ||
         Name.equals_insensitive("IDT") ||
         Name.equals_insensitive("COPY") ||
         Name.equals_insensitive("BCOPY") ||
         Name.equals_insensitive("DXOP") ||
         StringSwitch<bool>(Name.upper())
             .Cases("PSEG", "PEND", "CSEG", "CEND", true)
             .Cases("DSEG", "DEND", "LOAD", "SREF", true)
             .Cases("UNL", "LIST", "PAGE", "TITL", true)
             .Default(false);
}

bool TMS9900AsmParser::isKnownMnemonic(StringRef Name) const {
  if (isXas99Dialect() && XasXops.count(Name.upper()))
    return true;

  // TMS9900 instruction mnemonics (case-insensitive)
  return StringSwitch<bool>(Name.upper())
    // Format 1: Dual operand (MOV, ADD, etc.)
    .Case("A", true)
    .Case("AB", true)
    .Case("C", true)
    .Case("CB", true)
    .Case("S", true)
    .Case("SB", true)
    .Case("SOC", true)
    .Case("SOCB", true)
    .Case("SZC", true)
    .Case("SZCB", true)
    .Case("MOV", true)
    .Case("MOVB", true)
    .Case("COC", true)
    .Case("CZC", true)
    .Case("XOR", true)
    // Format 2: Jump/CRU
    .Case("JMP", true)
    .Case("JLT", true)
    .Case("JLE", true)
    .Case("JEQ", true)
    .Case("JHE", true)
    .Case("JGT", true)
    .Case("JNE", true)
    .Case("JNC", true)
    .Case("JOC", true)
    .Case("JNO", true)
    .Case("JL", true)
    .Case("JH", true)
    .Case("JOP", true)
    .Case("SBO", true)
    .Case("SBZ", true)
    .Case("TB", true)
    // Format 3: Logical
    .Case("XOP", true)
    .Case("LDCR", true)
    .Case("STCR", true)
    .Case("MPY", true)
    .Case("DIV", true)
    // Format 4: CRU multi-bit
    // Format 5: Register shift
    .Case("SRA", true)
    .Case("SRL", true)
    .Case("SLA", true)
    .Case("SRC", true)
    // Format 6: Single operand
    .Case("BLWP", true)
    .Case("B", true)
    .Case("X", true)
    .Case("CLR", true)
    .Case("NEG", true)
    .Case("INV", true)
    .Case("INC", true)
    .Case("INCT", true)
    .Case("DEC", true)
    .Case("DECT", true)
    .Case("BL", true)
    .Case("SWPB", true)
    .Case("SETO", true)
    .Case("ABS", true)
    // Format 7: Control
    .Case("RTWP", true)
    .Case("IDLE", true)
    .Case("RSET", true)
    .Case("CKOF", true)
    .Case("CKON", true)
    .Case("LREX", true)
    // Format 8: Immediate
    .Case("LI", true)
    .Case("AI", true)
    .Case("ANDI", true)
    .Case("ORI", true)
    .Case("CI", true)
    // Format 9: Immediate extended
    .Case("LWPI", true)
    .Case("LIMI", true)
    .Case("STST", true)
    .Case("STWP", true)
    // Pseudo-ops
    .Case("NOP", true)
    .Case("RT", true)
    .Default(false);
}

MCRegister TMS9900AsmParser::getRegisterByNumber(unsigned Number) const {
  static constexpr MCRegister Registers[] = {
      TMS9900::R0,  TMS9900::R1,  TMS9900::R2,  TMS9900::R3,
      TMS9900::R4,  TMS9900::R5,  TMS9900::R6,  TMS9900::R7,
      TMS9900::R8,  TMS9900::R9,  TMS9900::R10, TMS9900::R11,
      TMS9900::R12, TMS9900::R13, TMS9900::R14, TMS9900::R15};
  return Number < std::size(Registers) ? Registers[Number]
                                       : TMS9900::NoRegister;
}

bool TMS9900AsmParser::operandAllowsRegister(StringRef Mnemonic,
                                              unsigned OperandIndex) const {
  unsigned RegisterMask =
      StringSwitch<unsigned>(Mnemonic.upper())
          .Cases("A", "AB", "C", "CB", 0x3)
          .Cases("S", "SB", "SOC", "SOCB", 0x3)
          .Cases("SZC", "SZCB", "MOV", "MOVB", 0x3)
          .Cases("COC", "CZC", "XOR", "MPY", 0x3)
          .Case("DIV", 0x3)
          .Cases("XOP", "LDCR", "STCR", 0x1)
          .Cases("SRA", "SRL", "SLA", "SRC", 0x1)
          .Cases("BLWP", "B", "X", "CLR", 0x1)
          .Cases("NEG", "INV", "INC", "INCT", 0x1)
          .Cases("DEC", "DECT", "BL", "SWPB", 0x1)
          .Cases("SETO", "ABS", "LI", "AI", 0x1)
          .Cases("ANDI", "ORI", "CI", "STST", 0x1)
          .Case("STWP", 0x1)
          .Default(0);
  return OperandIndex < 2 && (RegisterMask & (1U << OperandIndex));
}

bool TMS9900AsmParser::parseRegisterName(MCRegister &RegNo) {
  StringRef Name = Parser.getTok().getIdentifier();

  // Try case-insensitive register matching
  // Convert to uppercase since register names are defined as R0, R1, etc.
  RegNo = MatchRegisterName(Name.upper());
  if (RegNo == TMS9900::NoRegister) {
    // Try alternate names
    RegNo = MatchRegisterAltName(Name.upper());
  }
  if (RegNo == TMS9900::NoRegister && isXas99Dialect()) {
    auto It = XasRegisterAliases.find(Name.upper());
    if (It != XasRegisterAliases.end())
      RegNo = It->second;
  }

  return RegNo != TMS9900::NoRegister;
}

bool TMS9900AsmParser::parseXasRegisterValue(MCRegister &RegNo) {
  if (Parser.getTok().is(AsmToken::Identifier) && parseRegisterName(RegNo)) {
    Parser.Lex();
    return false;
  }

  const MCExpr *Expr;
  if (parseExpression(Expr))
    return true;

  int64_t Value;
  if (!Expr->evaluateAsAbsolute(Value) || Value < 0 || Value > 15)
    return Error(Parser.getTok().getLoc(),
                 "register value must be in the range 0..15");
  RegNo = getRegisterByNumber(Value);
  return false;
}

ParseStatus TMS9900AsmParser::tryParseRegisterOperand(MCRegister &RegNo,
                                                       SMLoc &StartLoc,
                                                       SMLoc &EndLoc) {
  ParseStatus Status = tryParseRegister(RegNo, StartLoc, EndLoc);
  if (!Status.isNoMatch() || !isXas99Dialect())
    return Status;

  if (Parser.getTok().isNot(AsmToken::Integer) &&
      Parser.getTok().isNot(AsmToken::Greater) &&
      Parser.getTok().isNot(AsmToken::Colon))
    return ParseStatus::NoMatch;

  StartLoc = Parser.getTok().getLoc();
  if (Parser.getTok().is(AsmToken::Integer)) {
    int64_t Value = Parser.getTok().getIntVal();
    if (Value < 0 || Value > 15) {
      Error(StartLoc, "register value must be in the range 0..15");
      return ParseStatus::Failure;
    }
    RegNo = getRegisterByNumber(Value);
    Parser.Lex();
  } else if (parseXasRegisterValue(RegNo)) {
    return ParseStatus::Failure;
  }
  EndLoc = Parser.getTok().getLoc();
  return ParseStatus::Success;
}

bool TMS9900AsmParser::parseRegister(MCRegister &Reg, SMLoc &StartLoc,
                                      SMLoc &EndLoc) {
  if (!tryParseRegister(Reg, StartLoc, EndLoc).isSuccess())
    return true;
  return false;
}

ParseStatus TMS9900AsmParser::tryParseRegister(MCRegister &Reg, SMLoc &StartLoc,
                                                SMLoc &EndLoc) {
  StartLoc = Parser.getTok().getLoc();

  if (Parser.getTok().isNot(AsmToken::Identifier))
    return ParseStatus::NoMatch;

  if (!parseRegisterName(Reg))
    return ParseStatus::NoMatch;

  EndLoc = Parser.getTok().getEndLoc();
  Parser.Lex(); // Consume the register token
  return ParseStatus::Success;
}

bool TMS9900AsmParser::parseExpression(const MCExpr *&Expr) {
  // Check for xas99 hex format: >XXXX
  if (Parser.getTok().is(AsmToken::Greater)) {
    Parser.getLexer().setLexHLASMIntegers(true);
    Parser.Lex(); // Consume '>' without rejecting >0080 as invalid octal!
    Parser.getLexer().setLexHLASMIntegers(isXas99Dialect());

    if (Parser.getTok().isNot(AsmToken::Integer) &&
        Parser.getTok().isNot(AsmToken::Identifier)) {
      return Error(Parser.getTok().getLoc(), "expected hex value after '>'");
    }

    // Parse the hex value - handle cases where lexer splits it
    // e.g., ">8C00" becomes tokens: ">", "8", "C00"
    std::string HexStr;

    // First part (could be integer or identifier)
    const char *PrevEnd = Parser.getTok().getEndLoc().getPointer();
    HexStr = Parser.getTok().getString().str();
    Parser.Lex();

    // Check for adjacent continuation tokens (handles ">8C00" -> "8"+"C00"
    // as well as ">0080" -> "00"+"80" in GNU mode without HLASM lexing!)
    while ((Parser.getTok().is(AsmToken::Identifier) ||
            Parser.getTok().is(AsmToken::Integer) ||
            Parser.getTok().is(AsmToken::BigNum)) &&
           Parser.getTok().getLoc().getPointer() == PrevEnd) {
      StringRef NextStr = Parser.getTok().getString();
      if (NextStr.empty() ||
          !llvm::all_of(NextStr, [](char C) { return isHexDigit(C); }))
        break;
      HexStr += NextStr.str();
      PrevEnd = Parser.getTok().getEndLoc().getPointer();
      Parser.Lex();
    }

    uint64_t Value;
    if (StringRef(HexStr).getAsInteger(16, Value)) {
      return Error(Parser.getTok().getLoc(), "invalid hex value");
    }

    Expr = MCConstantExpr::create(Value, getContext());
    return false;
  }

  if (getParser().parseExpression(Expr))
    return true;

  // LLVM lexes "->" as one token. In xas99 source it is subtraction followed
  // by a TI-style hexadecimal literal, as in LABEL->10.
  while (isXas99Dialect() && Parser.getTok().is(AsmToken::MinusGreater)) {
    Parser.Lex();
    if (Parser.getTok().isNot(AsmToken::Integer) &&
        Parser.getTok().isNot(AsmToken::Identifier))
      return Error(Parser.getTok().getLoc(), "expected hex value after '->'");

    std::string HexStr = Parser.getTok().getString().str();
    Parser.Lex();
    while (Parser.getTok().is(AsmToken::Identifier)) {
      StringRef Next = Parser.getTok().getString();
      if (Next.empty() || !isHexDigit(Next.front()))
        break;
      HexStr += Next.str();
      Parser.Lex();
    }

    uint64_t Value;
    if (StringRef(HexStr).getAsInteger(16, Value))
      return Error(Parser.getTok().getLoc(), "invalid hex value after '->'");
    Expr = MCBinaryExpr::createSub(
        Expr, MCConstantExpr::create(Value, getContext()), getContext());
  }
  return false;
}

ParseStatus TMS9900AsmParser::parseOperand(OperandVector &Operands,
                                           StringRef Mnemonic,
                                           unsigned OperandIndex) {
  SMLoc StartLoc = Parser.getTok().getLoc();

  // Check for '*' token (indirect addressing prefix)
  if (Parser.getTok().is(AsmToken::Star)) {
    Operands.push_back(TMS9900Operand::createToken("*", StartLoc));
    Parser.Lex(); // Consume '*'

    // Parse the register that follows
    SMLoc RegStart = Parser.getTok().getLoc();
    MCRegister RegNo;
    SMLoc RegEnd;

    if (!tryParseRegisterOperand(RegNo, RegStart, RegEnd).isSuccess()) {
      return Error(RegStart, "expected register after '*'");
    }
    Operands.push_back(TMS9900Operand::createReg(RegNo, RegStart, RegEnd));

    // Check for post-increment '+'
    if (Parser.getTok().is(AsmToken::Plus)) {
      SMLoc PlusLoc = Parser.getTok().getLoc();
      Operands.push_back(TMS9900Operand::createToken("+", PlusLoc));
      Parser.Lex(); // Consume '+'
    }
    return ParseStatus::Success;
  }

  // Check for '@' token (memory addressing prefix)
  if (Parser.getTok().is(AsmToken::At)) {
    Operands.push_back(TMS9900Operand::createToken("@", StartLoc));
    Parser.Lex(); // Consume '@'

    // Parse the offset/symbol
    const MCExpr *Expr;
    if (parseExpression(Expr))
      return ParseStatus::Failure;

    SMLoc ExprEnd = Parser.getTok().getLoc();
    Operands.push_back(TMS9900Operand::createImm(Expr, StartLoc, ExprEnd));

    // Check for indexed addressing: (Rn)
    if (Parser.getTok().is(AsmToken::LParen)) {
      SMLoc LParenLoc = Parser.getTok().getLoc();
      Operands.push_back(TMS9900Operand::createToken("(", LParenLoc));
      Parser.Lex(); // Consume '('

      // Parse register
      SMLoc RegStart = Parser.getTok().getLoc();
      MCRegister RegNo;
      SMLoc RegEnd;

      if (!tryParseRegisterOperand(RegNo, RegStart, RegEnd).isSuccess()) {
        return Error(RegStart, "expected register in indexed addressing");
      }
      if (RegNo == TMS9900::R0) {
        return Error(RegStart, "R0 cannot be used as an index register");
      }
      Operands.push_back(TMS9900Operand::createReg(RegNo, RegStart, RegEnd));

      if (Parser.getTok().isNot(AsmToken::RParen)) {
        return Error(Parser.getTok().getLoc(), "expected ')'");
      }
      SMLoc RParenLoc = Parser.getTok().getLoc();
      Operands.push_back(TMS9900Operand::createToken(")", RParenLoc));
      Parser.Lex(); // Consume ')'
    }
    return ParseStatus::Success;
  }

  // Check for register
  if ((!isXas99Dialect() ||
       operandAllowsRegister(Mnemonic, OperandIndex)) &&
      (Parser.getTok().is(AsmToken::Identifier) ||
       Parser.getTok().is(AsmToken::Integer) ||
       Parser.getTok().is(AsmToken::Greater))) {
    MCRegister RegNo;
    SMLoc EndLoc;

    ParseStatus Status = tryParseRegisterOperand(RegNo, StartLoc, EndLoc);
    if (Status.isSuccess()) {
      Operands.push_back(TMS9900Operand::createReg(RegNo, StartLoc, EndLoc));
      return ParseStatus::Success;
    }
    if (Status.isFailure())
      return ParseStatus::Failure;
  }

  // Check for xas99 hex format: >XXXX
  if (Parser.getTok().is(AsmToken::Greater)) {
    const MCExpr *Expr;
    if (parseExpression(Expr))
      return ParseStatus::Failure;

    SMLoc EndLoc = Parser.getTok().getLoc();
    Operands.push_back(TMS9900Operand::createImm(Expr, StartLoc, EndLoc));
    return ParseStatus::Success;
  }

  // Try to parse as immediate/expression
  const MCExpr *Expr;
  if (!getParser().parseExpression(Expr)) {
    SMLoc EndLoc = Parser.getTok().getLoc();
    Operands.push_back(TMS9900Operand::createImm(Expr, StartLoc, EndLoc));
    return ParseStatus::Success;
  }

  return ParseStatus::NoMatch;
}

ParseStatus TMS9900AsmParser::parseMemOperand(OperandVector &Operands) {
  SMLoc StartLoc = Parser.getTok().getLoc();

  // Consume '@'
  assert(Parser.getTok().is(AsmToken::At) && "Expected '@'");
  Parser.Lex();

  const MCExpr *Offset = nullptr;
  unsigned RegNo = TMS9900::R0; // Default to R0 for symbolic addressing

  // Parse the offset/symbol
  if (parseExpression(Offset))
    return ParseStatus::Failure;

  // Check for indexed addressing: @offset(Rn)
  if (Parser.getTok().is(AsmToken::LParen)) {
    Parser.Lex(); // Consume '('

    SMLoc RegStartLoc = Parser.getTok().getLoc();
    SMLoc RegEndLoc;
    MCRegister Reg;

    if (!tryParseRegisterOperand(Reg, RegStartLoc, RegEndLoc).isSuccess()) {
      return Error(RegStartLoc, "expected register in indexed addressing");
    }
    if (Reg == TMS9900::R0) {
      return Error(RegStartLoc, "R0 cannot be used as an index register");
    }

    RegNo = Reg;

    if (Parser.getTok().isNot(AsmToken::RParen)) {
      return Error(Parser.getTok().getLoc(), "expected ')'");
    }
    Parser.Lex(); // Consume ')'
  }

  SMLoc EndLoc = Parser.getTok().getLoc();
  Operands.push_back(TMS9900Operand::createMem(RegNo, Offset, StartLoc, EndLoc));
  return ParseStatus::Success;
}

ParseStatus TMS9900AsmParser::parseIndirectOperand(OperandVector &Operands) {
  SMLoc StartLoc = Parser.getTok().getLoc();

  // Consume '*'
  assert(Parser.getTok().is(AsmToken::Star) && "Expected '*'");
  Parser.Lex();

  // Parse register
  SMLoc RegStartLoc = Parser.getTok().getLoc();
  SMLoc RegEndLoc;
  MCRegister RegNo;

  if (!tryParseRegisterOperand(RegNo, RegStartLoc, RegEndLoc).isSuccess()) {
    return Error(RegStartLoc, "expected register after '*'");
  }

  // Check for post-increment: *Rn+
  if (Parser.getTok().is(AsmToken::Plus)) {
    Parser.Lex(); // Consume '+'
    SMLoc EndLoc = Parser.getTok().getLoc();
    Operands.push_back(TMS9900Operand::createPostIndReg(RegNo, StartLoc, EndLoc));
    return ParseStatus::Success;
  }

  SMLoc EndLoc = Parser.getTok().getLoc();
  Operands.push_back(TMS9900Operand::createIndReg(RegNo, StartLoc, EndLoc));
  return ParseStatus::Success;
}

ParseStatus TMS9900AsmParser::parsePostIndirectOperand(OperandVector &Operands) {
  // This is called when we specifically expect post-increment
  // Just delegate to parseIndirectOperand which handles both cases
  return parseIndirectOperand(Operands);
}

ParseStatus TMS9900AsmParser::parseBranchTarget(OperandVector &Operands) {
  SMLoc StartLoc = Parser.getTok().getLoc();

  if (Parser.getTok().is(AsmToken::At)) {
    Operands.push_back(TMS9900Operand::createToken("@", StartLoc));
    Parser.Lex(); // Consume '@'
    StartLoc = Parser.getTok().getLoc();
  }

  const MCExpr *Expr;
  if (getParser().parseExpression(Expr))
    return ParseStatus::Failure;

  SMLoc EndLoc = Parser.getTok().getLoc();
  Operands.push_back(TMS9900Operand::createImm(Expr, StartLoc, EndLoc));
  return ParseStatus::Success;
}

bool TMS9900AsmParser::parseInstruction(ParseInstructionInfo &Info,
                                         StringRef Name, SMLoc NameLoc,
                                         OperandVector &Operands) {
  if (Name == "*" && isXas99Dialect()) {
    Parser.eatToEndOfStatement();
    return false;
  }
  if (Name == "!" && isXas99Dialect())
    return parseXasLocalLabel(Info, NameLoc, Operands);

  bool InLabelField = isXasLabelField(NameLoc);

  // Check for xas99-style directives (no '.' prefix)
  // These look like instructions but are actually assembler directives
  if (!InLabelField) {
    if (Name.equals_insensitive("DATA"))
      return parseDirectiveDATA();
    if (Name.equals_insensitive("BYTE"))
      return parseDirectiveBYTE();
    if (Name.equals_insensitive("TEXT"))
      return parseDirectiveTEXT();
    if (Name.equals_insensitive("STRI"))
      return parseDirectiveSTRI();
    if (Name.equals_insensitive("FLOA"))
      return parseDirectiveFLOA();
    if (Name.equals_insensitive("BSS"))
      return parseDirectiveBSS();
    if (Name.equals_insensitive("BES"))
      return parseDirectiveBES();
    if (Name.equals_insensitive("EVEN"))
      return parseDirectiveEVEN();
    if (Name.equals_insensitive("DEF"))
      return parseDirectiveDEF();
    if (Name.equals_insensitive("REF"))
      return parseDirectiveREF();
    if (Name.equals_insensitive("AORG"))
      return parseDirectiveAORG();
    if (Name.equals_insensitive("EQU"))
      return parseDirectiveEQU(NameLoc);
    if (Name.equals_insensitive("REQU"))
      return parseDirectiveREQU(NameLoc);
    if (Name.equals_insensitive("END"))
      return parseDirectiveEND();
    if (Name.equals_insensitive("IDT"))
      return parseDirectiveIDT();
    if (Name.equals_insensitive("COPY"))
      return parseDirectiveCOPY();
    if (Name.equals_insensitive("BCOPY"))
      return parseDirectiveBCOPY();
    if (Name.equals_insensitive("DXOP"))
      return parseDirectiveDXOP();
    if (isKnownDirective(Name))
      return parseIgnoredDirective();
  }

  // xas99-style labels without colons:
  // If Name is not a known mnemonic or directive, treat it as a label
  // Then parse the rest of the line as the actual instruction
  if (InLabelField || (!isKnownMnemonic(Name) && !isKnownDirective(Name))) {
    // This looks like a label without a colon (xas99 style)
    StringRef LabelName = canonicalizeSymbolName(Name);
    if (XasRegisterAliases.count(LabelName))
      return Error(NameLoc, "register alias is already defined");
    MCSymbol *Sym = getContext().getOrCreateSymbol(LabelName);

    // If there's nothing more on the line, we're done (label-only line)
    if (Parser.getTok().is(AsmToken::EndOfStatement)) {
      getStreamer().emitLabel(Sym);
      return false;
    }

    // Get the actual mnemonic/directive that follows the label
    if (Parser.getTok().isNot(AsmToken::Identifier)) {
      return Error(Parser.getTok().getLoc(),
                   "expected instruction or directive after label");
    }

    // Get and lowercase the mnemonic to match LLVM's convention
    StringRef RawName = Parser.getTok().getIdentifier();
    Name = Saver.save(RawName.lower());
    NameLoc = Parser.getTok().getLoc();
    Parser.Lex(); // Consume the actual mnemonic

    // Now check if this new Name is a directive
    if (Name.equals_insensitive("DATA")) {
      getStreamer().emitValueToAlignment(Align(2));
      getStreamer().emitLabel(Sym);
      return parseDirectiveDATA(/*AlignData=*/false);
    }
    if (Name.equals_insensitive("AORG")) {
      if (parseDirectiveAORG())
        return true;
      getStreamer().emitLabel(Sym);
      return false;
    }
    if (Name.equals_insensitive("EQU")) {
      const MCExpr *Expr;
      if (parseExpression(Expr))
        return true;
      getStreamer().emitAssignment(Sym, Expr);
      int64_t Value;
      if (Expr->evaluateAsAbsolute(Value) && Value >= 0 && Value <= 15)
        XasRegisterAliases.try_emplace(LabelName,
                                       getRegisterByNumber(Value));
      return expectEndOfStatement("EQU");
    }
    if (Name.equals_insensitive("REQU")) {
      MCRegister RegNo;
      if (parseXasRegisterValue(RegNo))
        return true;
      XasRegisterAliases.try_emplace(LabelName, RegNo);
      return expectEndOfStatement("REQU");
    }
    if (Name.equals_insensitive("BES")) {
      if (parseDirectiveBES())
        return true;
      getStreamer().emitLabel(Sym);
      return false;
    }
    if (Name.equals_insensitive("EVEN")) {
      if (parseDirectiveEVEN())
        return true;
      getStreamer().emitLabel(Sym);
      return false;
    }

    if (isKnownMnemonic(Name))
      getStreamer().emitValueToAlignment(Align(2));
    getStreamer().emitLabel(Sym);

    if (Name.equals_insensitive("BYTE")) {
      return parseDirectiveBYTE();
    }
    if (Name.equals_insensitive("TEXT")) {
      return parseDirectiveTEXT();
    }
    if (Name.equals_insensitive("STRI")) {
      return parseDirectiveSTRI();
    }
    if (Name.equals_insensitive("FLOA")) {
      return parseDirectiveFLOA();
    }
    if (Name.equals_insensitive("BSS")) {
      return parseDirectiveBSS();
    }
    if (Name.equals_insensitive("DEF")) {
      return parseDirectiveDEF();
    }
    if (Name.equals_insensitive("REF")) {
      return parseDirectiveREF();
    }
    if (Name.equals_insensitive("END")) {
      return parseDirectiveEND();
    }
    if (Name.equals_insensitive("IDT")) {
      return parseDirectiveIDT();
    }
    if (Name.equals_insensitive("COPY")) {
      return parseDirectiveCOPY();
    }
    if (Name.equals_insensitive("BCOPY")) {
      return parseDirectiveBCOPY();
    }
    if (Name.equals_insensitive("DXOP")) {
      return parseDirectiveDXOP();
    }
    if (isKnownDirective(Name)) {
      return parseIgnoredDirective();
    }
    // Continue with instruction parsing below
  }

  int XopMode = -1;
  if (isXas99Dialect()) {
    auto It = XasXops.find(Name.upper());
    if (It != XasXops.end()) {
      XopMode = It->second;
      Name = "xop";
    }
  }

  getStreamer().emitValueToAlignment(Align(2));

  // First operand is the mnemonic itself
  Operands.push_back(TMS9900Operand::createToken(Name, NameLoc));

  // If there are no operands, we're done
  if (Parser.getTok().is(AsmToken::EndOfStatement))
    return false;
  bool HasNoOperands =
      StringSwitch<bool>(Name.upper())
          .Cases("RTWP", "IDLE", "RSET", "CKOF", true)
          .Cases("CKON", "LREX", "NOP", "RT", true)
          .Default(false);
  if (HasNoOperands && consumeXasTrailingComment())
    return false;

  // Parse first operand
  unsigned OperandIndex = 0;
  if (!parseOperand(Operands, Name, OperandIndex).isSuccess()) {
    return Error(Parser.getTok().getLoc(), "unexpected token in operand");
  }

  // Parse additional operands separated by comma
  while (Parser.getTok().is(AsmToken::Comma)) {
    Parser.Lex(); // Consume comma
    ++OperandIndex;

    if (!parseOperand(Operands, Name, OperandIndex).isSuccess()) {
      return Error(Parser.getTok().getLoc(), "unexpected token in operand");
    }
  }

  if (XopMode >= 0) {
    SMLoc Loc = Parser.getTok().getLoc();
    Operands.push_back(TMS9900Operand::createImm(
        MCConstantExpr::create(XopMode, getContext()), Loc, Loc));
  }

  consumeXasTrailingComment();
  if (Parser.getTok().isNot(AsmToken::EndOfStatement)) {
    return Error(Parser.getTok().getLoc(),
                 "unexpected token, expected end of statement");
  }

  return false;
}

bool TMS9900AsmParser::parseXasLocalLabel(ParseInstructionInfo &Info,
                                          SMLoc LabelLoc,
                                          OperandVector &Operands) {
  // Only the first exclamation mark marks a local definition. Any additional
  // marks are part of its name; counts select distance only in references.
  SmallString<16> LocalName;
  const char *LabelEnd = LabelLoc.getPointer() + 1;
  while (Parser.getTok().is(AsmToken::Exclaim)) {
    LabelEnd = Parser.getTok().getEndLoc().getPointer();
    LocalName.push_back('!');
    Parser.Lex();
  }

  StringRef Name = Saver.save(StringRef(LocalName));
  if (Parser.getTok().is(AsmToken::Identifier) &&
      Parser.getTok().getLoc().getPointer() == LabelEnd) {
    LocalName += Parser.getTok().getIdentifier().upper();
    Name = Saver.save(StringRef(LocalName));
    Parser.Lex();
  }
  if (Parser.getTok().is(AsmToken::Colon))
    Parser.Lex();

  XasLocalLabelState &State = XasLocalLabels[Name];
  MCSymbol *Symbol = getXasLocalLabel(Name, ++State.Defined);

  if (Parser.getTok().is(AsmToken::EndOfStatement)) {
    getStreamer().emitLabel(Symbol);
    return false;
  }
  if (Parser.getTok().isNot(AsmToken::Identifier))
    return Error(Parser.getTok().getLoc(),
                 "expected instruction or directive after local label");

  StringRef Mnemonic = Saver.save(Parser.getTok().getIdentifier().lower());
  SMLoc MnemonicLoc = Parser.getTok().getLoc();
  Parser.Lex();

  if (Mnemonic.equals_insensitive("DATA") || isKnownMnemonic(Mnemonic))
    getStreamer().emitValueToAlignment(Align(2));

  if (Mnemonic.equals_insensitive("AORG")) {
    if (parseDirectiveAORG())
      return true;
    getStreamer().emitLabel(Symbol);
    return false;
  }
  if (Mnemonic.equals_insensitive("BES")) {
    if (parseDirectiveBES())
      return true;
    getStreamer().emitLabel(Symbol);
    return false;
  }
  if (Mnemonic.equals_insensitive("EVEN")) {
    if (parseDirectiveEVEN())
      return true;
    getStreamer().emitLabel(Symbol);
    return false;
  }
  if (Mnemonic.equals_insensitive("EQU"))
    return Error(LabelLoc, "xas99 local labels cannot be used with EQU");

  getStreamer().emitLabel(Symbol);
  return parseInstruction(Info, Mnemonic, MnemonicLoc, Operands);
}

bool TMS9900AsmParser::matchAndEmitInstruction(SMLoc IDLoc, unsigned &Opcode,
                                                OperandVector &Operands,
                                                MCStreamer &Out,
                                                uint64_t &ErrorInfo,
                                                bool MatchingInlineAsm) {
  // If Operands is empty, a directive was already handled in ParseInstruction
  if (Operands.empty())
    return false;

  MCInst Inst;

  unsigned MatchResult =
      MatchInstructionImpl(Operands, Inst, ErrorInfo, MatchingInlineAsm);

  switch (MatchResult) {
  case Match_Success:
    Out.emitInstruction(Inst, STI);
    return false;
  case Match_MnemonicFail:
    return Error(IDLoc, "unrecognized instruction mnemonic");
  case Match_InvalidOperand: {
    SMLoc ErrorLoc = IDLoc;
    if (ErrorInfo != ~0ULL) {
      if (ErrorInfo >= Operands.size())
        return Error(IDLoc, "too few operands for instruction");

      ErrorLoc = ((TMS9900Operand &)*Operands[ErrorInfo]).getStartLoc();
      if (ErrorLoc == SMLoc())
        ErrorLoc = IDLoc;
    }
    return Error(ErrorLoc, "invalid operand for instruction");
  }
  case Match_MissingFeature:
    return Error(IDLoc, "instruction requires a CPU feature not currently enabled");
  default:
    return Error(IDLoc, "unknown error matching instruction");
  }
}

unsigned TMS9900AsmParser::validateTargetOperandClass(MCParsedAsmOperand &Op,
                                                       unsigned Kind) {
  return Match_InvalidOperand;
}

ParseStatus TMS9900AsmParser::parseDirective(AsmToken DirectiveID) {
  StringRef IDVal = DirectiveID.getIdentifier();

  // Handle xas99 directives
  if (isXas99Dialect() && IDVal.equals_insensitive(".DEFM"))
    return parseDirectiveDEFM(DirectiveID.getLoc()) ? ParseStatus::Failure
                                                    : ParseStatus::Success;
  if (IDVal.equals_insensitive("DATA"))
    return parseDirectiveDATA() ? ParseStatus::Failure : ParseStatus::Success;
  if (IDVal.equals_insensitive("BYTE"))
    return parseDirectiveBYTE() ? ParseStatus::Failure : ParseStatus::Success;
  if (IDVal.equals_insensitive("FLOA"))
    return parseDirectiveFLOA() ? ParseStatus::Failure : ParseStatus::Success;
  if (IDVal.equals_insensitive("BSS"))
    return parseDirectiveBSS() ? ParseStatus::Failure : ParseStatus::Success;
  if (IDVal.equals_insensitive("DEF"))
    return parseDirectiveDEF() ? ParseStatus::Failure : ParseStatus::Success;
  if (IDVal.equals_insensitive("AORG"))
    return parseDirectiveAORG() ? ParseStatus::Failure : ParseStatus::Success;

  // .word is target-dependent; on TMS9900 it emits 16-bit values (same as DATA)
  if (IDVal == ".word")
    return parseDirectiveDATA(/*AlignData=*/false) ? ParseStatus::Failure
                                                   : ParseStatus::Success;

  return ParseStatus::NoMatch;
}

bool TMS9900AsmParser::parseDirectiveDATA(bool AlignData) {
  // DATA value[,value...]
  // Emit 16-bit words
  if (AlignData)
    getStreamer().emitValueToAlignment(Align(2));
  do {
    const MCExpr *Expr;
    if (parseExpression(Expr))
      return true;

    getStreamer().emitValue(Expr, 2); // 2 bytes = 16-bit word

  } while (Parser.getTok().is(AsmToken::Comma) && (Parser.Lex(), true));

  return expectEndOfStatement("DATA");
}

bool TMS9900AsmParser::parseDirectiveBYTE() {
  // BYTE value[,value...]
  // Emit 8-bit bytes
  do {
    const MCExpr *Expr;
    if (parseExpression(Expr))
      return true;

    getStreamer().emitValue(Expr, 1); // 1 byte

  } while (Parser.getTok().is(AsmToken::Comma) && (Parser.Lex(), true));

  return expectEndOfStatement("BYTE");
}

bool TMS9900AsmParser::parseDirectiveBSS() {
  // BSS size
  // Reserve size bytes of zero-filled space
  const MCExpr *Expr;
  if (parseExpression(Expr))
    return true;

  int64_t Size;
  if (!Expr->evaluateAsAbsolute(Size)) {
    return Error(Parser.getTok().getLoc(), "BSS size must be absolute");
  }
  if (Size < 0)
    return Error(Parser.getTok().getLoc(), "BSS size cannot be negative");

  getStreamer().emitZeros(Size);
  return expectEndOfStatement("BSS");
}

bool TMS9900AsmParser::parseDirectiveDEF() {
  // DEF symbol[,symbol...]
  // Export symbols (make them global)
  do {
    if (Parser.getTok().isNot(AsmToken::Identifier))
      return Error(Parser.getTok().getLoc(), "expected symbol name");

    StringRef Name =
        canonicalizeSymbolName(Parser.getTok().getIdentifier());
    MCSymbol *Sym = getContext().getOrCreateSymbol(Name);
    getStreamer().emitSymbolAttribute(Sym, MCSA_Global);

    Parser.Lex(); // Consume symbol

  } while (Parser.getTok().is(AsmToken::Comma) && (Parser.Lex(), true));

  return expectEndOfStatement("DEF");
}

bool TMS9900AsmParser::parseDirectiveAORG() {
  // AORG address
  // Set assembly origin (absolute origin)
  SMLoc AddressLoc = Parser.getTok().getLoc();
  const MCExpr *Expr;
  if (parseExpression(Expr))
    return true;

  int64_t Address;
  if (!Expr->evaluateAsAbsolute(Address)) {
    return Error(Parser.getTok().getLoc(), "AORG address must be absolute");
  }
  if (Address < 0 || Address > 0xffff)
    return Error(AddressLoc, "AORG address must be in the range 0..65535");

  getStreamer().emitValueToOffset(Expr, 0, AddressLoc);
  return expectEndOfStatement("AORG");
}

bool TMS9900AsmParser::parseDirectiveTEXT() {
  // TEXT 'string'[,"string"...]
  do {
    std::string Data;
    if (parseXasTextValue(Data))
      return true;
    getStreamer().emitBytes(Data);
  } while (Parser.getTok().is(AsmToken::Comma) && (Parser.Lex(), true));

  return expectEndOfStatement("TEXT");
}

bool TMS9900AsmParser::parseDirectiveSTRI() {
  std::string Data;
  do {
    std::string Part;
    if (parseXasTextValue(Part))
      return true;
    Data += Part;
  } while (Parser.getTok().is(AsmToken::Comma) && (Parser.Lex(), true));

  if (Data.size() > UINT8_MAX)
    return Error(Parser.getTok().getLoc(),
                 "STRI value cannot exceed 255 bytes");
  getStreamer().emitInt8(Data.size());
  getStreamer().emitBytes(Data);
  return expectEndOfStatement("STRI");
}

static bool encodeXasRadix100(StringRef Literal,
                              std::array<uint8_t, 8> &Bytes) {
  bool Negative = Literal.consume_front("-");
  Literal.consume_front("+");
  if (Literal.empty())
    return true;

  size_t Dot = Literal.find('.');
  if (Dot != StringRef::npos && Literal.find('.', Dot + 1) != StringRef::npos)
    return true;

  StringRef Integer = Dot == StringRef::npos ? Literal : Literal.take_front(Dot);
  StringRef Fraction =
      Dot == StringRef::npos ? StringRef() : Literal.drop_front(Dot + 1);
  if (Integer.empty() && Fraction.empty())
    return true;
  if (!llvm::all_of(Integer, [](char C) { return isDigit(C); }) ||
      !llvm::all_of(Fraction, [](char C) { return isDigit(C); }))
    return true;

  while (Integer.starts_with("0"))
    Integer = Integer.drop_front();
  while (Fraction.ends_with("0"))
    Fraction = Fraction.drop_back();

  if (Integer.empty() && Fraction.empty()) {
    Bytes.fill(0);
    return false;
  }

  SmallString<64> Mantissa;
  int Exponent;
  if (!Integer.empty()) {
    Exponent = (Integer.size() - 1) / 2;
    if (Integer.size() % 2)
      Mantissa.push_back('0');
    Mantissa += Integer;
    Mantissa += Fraction;
  } else {
    size_t FirstNonzero = 0;
    while (FirstNonzero < Fraction.size() && Fraction[FirstNonzero] == '0')
      ++FirstNonzero;
    if (FirstNonzero == Fraction.size()) {
      Bytes.fill(0);
      return false;
    }
    Exponent = -static_cast<int>(FirstNonzero / 2) - 1;
    Mantissa += Fraction.drop_front((FirstNonzero / 2) * 2);
  }

  if (Exponent < -64 || Exponent > 63)
    return true;
  while (Mantissa.size() < 14)
    Mantissa.push_back('0');

  Bytes[0] = static_cast<uint8_t>(Exponent + 0x40);
  for (size_t I = 0; I < 7; ++I)
    Bytes[I + 1] =
        static_cast<uint8_t>((Mantissa[I * 2] - '0') * 10 +
                             Mantissa[I * 2 + 1] - '0');
  if (Negative) {
    Bytes[0] = static_cast<uint8_t>(~Bytes[0]);
    Bytes[1] = static_cast<uint8_t>(0U - Bytes[1]);
  }
  return false;
}

bool TMS9900AsmParser::parseDirectiveFLOA() {
  do {
    SMLoc StartLoc = Parser.getTok().getLoc();
    const char *Start = StartLoc.getPointer();
    const char *End = Start;
    bool HaveToken = false;
    while (Parser.getTok().isNot(AsmToken::Comma) &&
           Parser.getTok().isNot(AsmToken::EndOfStatement) &&
           Parser.getTok().isNot(AsmToken::Eof)) {
      if (HaveToken && isTokenStartOfTrailingComment(Parser.getTok()))
        break;
      HaveToken = true;
      End = Parser.getTok().getEndLoc().getPointer();
      Parser.Lex();
    }
    if (!HaveToken)
      return Error(StartLoc, "expected floating-point literal after FLOA");

    SmallString<64> Literal;
    for (char C : StringRef(Start, End - Start))
      if (!isSpace(C))
        Literal.push_back(C);

    std::array<uint8_t, 8> Bytes;
    if (encodeXasRadix100(Literal, Bytes))
      return Error(StartLoc, "invalid TI radix-100 floating-point literal");
    for (uint8_t Byte : Bytes)
      getStreamer().emitInt8(Byte);
  } while (Parser.getTok().is(AsmToken::Comma) && (Parser.Lex(), true));

  return expectEndOfStatement("FLOA");
}

bool TMS9900AsmParser::parseDirectiveBES() {
  const MCExpr *Expr;
  if (parseExpression(Expr))
    return true;

  int64_t Size;
  if (!Expr->evaluateAsAbsolute(Size))
    return Error(Parser.getTok().getLoc(), "BES size must be absolute");
  if (Size < 0)
    return Error(Parser.getTok().getLoc(), "BES size cannot be negative");

  getStreamer().emitZeros(Size);
  return expectEndOfStatement("BES");
}

bool TMS9900AsmParser::parseDirectiveEVEN() {
  if (expectEndOfStatement("EVEN"))
    return true;
  getStreamer().emitValueToAlignment(Align(2));
  return false;
}

bool TMS9900AsmParser::parseDirectiveREF() {
  // REF symbol[,symbol...]
  // Import external symbols (like .extern)
  do {
    if (Parser.getTok().isNot(AsmToken::Identifier)) {
      return Error(Parser.getTok().getLoc(), "expected symbol name after REF");
    }

    StringRef SymName =
        canonicalizeSymbolName(Parser.getTok().getIdentifier());
    MCSymbol *Sym = getContext().getOrCreateSymbol(SymName);
    // Mark as external/undefined - the linker will resolve it
    (void)Sym; // Symbol is created, linker will handle it
    Parser.Lex(); // Consume symbol

  } while (Parser.getTok().is(AsmToken::Comma) && (Parser.Lex(), true));

  return expectEndOfStatement("REF");
}

bool TMS9900AsmParser::parseDirectiveEQU(SMLoc NameLoc) {
  // label EQU value
  // Note: The label was already parsed before we got here
  // This is called when we see "EQU" as the "instruction"
  // The label should have been parsed by the main parser loop

  // Parse the value
  const MCExpr *Expr;
  if (parseExpression(Expr))
    return true;

  // For EQU, we need the label that preceded this directive
  // Unfortunately, the label is handled by the main parser before ParseInstruction
  // We'll emit a warning - proper EQU support requires parser integration
  return Error(NameLoc, "EQU directive requires label (use: LABEL EQU value)");
}

bool TMS9900AsmParser::parseDirectiveREQU(SMLoc NameLoc) {
  return Error(NameLoc,
               "REQU directive requires label (use: LABEL REQU register)");
}

bool TMS9900AsmParser::parseDirectiveEND() {
  // xas99 permits an optional entry symbol. ELF linkers select the entry point,
  // but accepting the expression preserves source compatibility.
  if (Parser.getTok().isNot(AsmToken::EndOfStatement) &&
      Parser.getTok().isNot(AsmToken::Eof)) {
    const MCExpr *Entry;
    if (parseExpression(Entry))
      return true;
    if (Parser.getTok().isNot(AsmToken::EndOfStatement))
      return Error(Parser.getTok().getLoc(),
                   "unexpected token after END entry symbol");
  }

  while (Parser.getTok().isNot(AsmToken::Eof))
    Parser.Lex();
  return false;
}

bool TMS9900AsmParser::parseDirectiveIDT() {
  if (Parser.getTok().isNot(AsmToken::EndOfStatement)) {
    std::string Name;
    if (parseStringLiteral(Name))
      return true;
  }
  return expectEndOfStatement("IDT");
}

bool TMS9900AsmParser::parseDirectiveCOPY() {
  return Parser.parseInclude();
}

bool TMS9900AsmParser::parseDirectiveBCOPY() {
  SMLoc FilenameLoc = Parser.getTok().getLoc();
  std::string Filename;
  if (parseStringLiteral(Filename) || expectEndOfStatement("BCOPY"))
    return true;

  std::string IncludedFile;
  SourceMgr &SM = Parser.getSourceManager();
  unsigned BufferID = SM.AddIncludeFile(Filename, FilenameLoc, IncludedFile);
  if (!BufferID)
    return Error(FilenameLoc, "could not find BCOPY file '" + Filename + "'");
  getStreamer().emitBytes(SM.getMemoryBuffer(BufferID)->getBuffer());
  return false;
}

bool TMS9900AsmParser::parseDirectiveDXOP() {
  if (Parser.getTok().isNot(AsmToken::Identifier))
    return Error(Parser.getTok().getLoc(), "expected DXOP mnemonic");
  StringRef Name = canonicalizeSymbolName(Parser.getTok().getIdentifier());
  Parser.Lex();
  if (Parser.parseComma())
    return true;

  const MCExpr *Expr;
  if (parseExpression(Expr))
    return true;
  int64_t Mode;
  if (!Expr->evaluateAsAbsolute(Mode) || Mode < 0 || Mode > 15)
    return Error(Parser.getTok().getLoc(),
                 "DXOP vector must be in the range 0..15");
  if (XasXops.count(Name))
    return Error(Parser.getTok().getLoc(), "DXOP mnemonic is already defined");

  XasXops[Name] = Mode;
  return expectEndOfStatement("DXOP");
}

bool TMS9900AsmParser::parseDirectiveDEFM(SMLoc DirectiveLoc) {
  if (Parser.getTok().isNot(AsmToken::Identifier))
    return Error(Parser.getTok().getLoc(), "expected macro name after .DEFM");

  std::string MacroName = "." + Parser.getTok().getIdentifier().upper();
  Parser.Lex();
  if (expectEndOfStatement(".DEFM"))
    return true;
  Parser.Lex();

  AsmToken StartToken = Parser.getTok();
  AsmToken EndToken;
  while (true) {
    if (Parser.getTok().is(AsmToken::Eof))
      return Error(DirectiveLoc, "no matching .ENDM in macro definition");

    if (Parser.getTok().is(AsmToken::Identifier) &&
        Parser.getTok().getIdentifier().equals_insensitive(".ENDM")) {
      EndToken = Parser.getTok();
      Parser.Lex();
      if (Parser.getTok().isNot(AsmToken::EndOfStatement))
        return Error(Parser.getTok().getLoc(),
                     "unexpected token in .ENDM directive");
      break;
    }

    if (Parser.getTok().is(AsmToken::Identifier) &&
        Parser.getTok().getIdentifier().equals_insensitive(".DEFM"))
      return Error(Parser.getTok().getLoc(),
                   "cannot define a macro within an xas99 macro");
    Parser.eatToEndOfStatement();
  }

  if (getContext().lookupMacro(MacroName))
    return Error(DirectiveLoc, "macro '" + MacroName + "' is already defined");

  StringRef Body(StartToken.getLoc().getPointer(),
                 EndToken.getLoc().getPointer() -
                     StartToken.getLoc().getPointer());
  SmallString<256> RewrittenBody;
  bool InSingleQuote = false;
  bool InDoubleQuote = false;
  for (size_t I = 0; I < Body.size();) {
    char C = Body[I];
    if (C == '\'' && !InDoubleQuote) {
      RewrittenBody.push_back(C);
      if (InSingleQuote && I + 1 < Body.size() && Body[I + 1] == '\'') {
        RewrittenBody.push_back(Body[I + 1]);
        I += 2;
        continue;
      }
      InSingleQuote = !InSingleQuote;
      ++I;
      continue;
    }
    if (C == '"' && !InSingleQuote) {
      InDoubleQuote = !InDoubleQuote;
      RewrittenBody.push_back(C);
      ++I;
      continue;
    }
    if (C != '#' || InSingleQuote || InDoubleQuote ||
        I + 1 == Body.size() || !isDigit(Body[I + 1])) {
      RewrittenBody.push_back(C);
      ++I;
      continue;
    }

    size_t NumberStart = ++I;
    while (I < Body.size() && isDigit(Body[I]))
      ++I;
    unsigned Number;
    if (Body.slice(NumberStart, I).getAsInteger(10, Number) || Number == 0 ||
        Number > 32)
      return Error(DirectiveLoc,
                   "xas99 macro argument must be in the range #1..#32");
    RewrittenBody += "\\p";
    RewrittenBody += utostr(Number);
    RewrittenBody += "\\()";
  }

  MCAsmMacroParameters Parameters;
  Parameters.reserve(32);
  for (unsigned I = 1; I <= 32; ++I) {
    MCAsmMacroParameter Parameter;
    Parameter.Name = Saver.save("p" + utostr(I));
    Parameters.push_back(std::move(Parameter));
  }

  StringRef SavedName = Saver.save(MacroName);
  StringRef SavedBody = Saver.save(StringRef(RewrittenBody));
  getContext().defineMacro(
      SavedName, MCAsmMacro(SavedName, SavedBody, std::move(Parameters)));
  return false;
}

bool TMS9900AsmParser::parseIgnoredDirective() {
  while (Parser.getTok().isNot(AsmToken::EndOfStatement) &&
         Parser.getTok().isNot(AsmToken::Eof))
    Parser.Lex();
  return false;
}

extern "C" LLVM_EXTERNAL_VISIBILITY void LLVMInitializeTMS9900AsmParser() {
  RegisterMCAsmParser<TMS9900AsmParser> X(getTheTMS9900Target());
}
