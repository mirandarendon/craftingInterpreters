#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "compiler.h"
#include "memory.h" // ch22q4
#include "object.h"
#include "scanner.h"

#ifdef DEBUG_PRINT_CODE
#include "debug.h"
#endif

typedef struct {
  Token current;
  Token previous;
  bool hadError;
  bool panicMode;
} Parser;

typedef enum {
  PREC_NONE,
  PREC_ASSIGNMENT,  // =
  PREC_CONDITIONAL, // ?: ch17q3
  PREC_OR,          // or
  PREC_AND,         // and
  PREC_EQUALITY,    // == !=
  PREC_COMPARISON,  // < > <= >=
  PREC_TERM,        // + -
  PREC_FACTOR,      // * /
  PREC_UNARY,       // ! -
  PREC_CALL,        // . ()
  PREC_PRIMARY
} Precedence;

typedef void (*ParseFn)(bool canAssign);

typedef struct {
  ParseFn prefix;
  ParseFn infix;
  Precedence precedence;
} ParseRule;

typedef struct {
  Token name;
  int depth;
  bool isConst;   // ch22q3
  ObjString* key; // ch22q1: interned name
  int shadowed;   // ch22q1: older local with this name, or -1
  bool isCaptured;
} Local;

typedef struct {
  uint8_t index;
  bool isLocal;
  bool isConst; // ch22q3: captured consts stay read-only
} Upvalue;

typedef enum {
  TYPE_FUNCTION,
  TYPE_SCRIPT
} FunctionType;

typedef struct Compiler {
  struct Compiler* enclosing;
  ObjFunction* function;
  FunctionType type;

  Local* locals;     // ch22q4: grows, no 256 cap
  int localCount;
  int localCapacity; // ch22q4
  Upvalue upvalues[UINT8_COUNT];
  int scopeDepth;
  Table localNames;  // ch22q1: name -> newest local
  int loopStart;      // ch23q2: continue target, -1 if not in a loop
  int loopScopeDepth; // ch23q2: locals deeper than this get popped
  Table stringConstants; // ch21q1: name -> constant index, per chunk
} Compiler;

#define MAX_LOCALS (1 << 24) // ch22q4: 24-bit slot operand

Parser parser;
Compiler* current = NULL;

static Chunk* currentChunk() {
  return &current->function->chunk;
}

static void errorAt(Token* token, const char* message) {
  if (parser.panicMode) return;
  parser.panicMode = true;
  fprintf(stderr, "[line %d] Error", token->line);

  if (token->type == TOKEN_EOF) {
    fprintf(stderr, " at end");
  } else if (token->type == TOKEN_ERROR) {
    // Nothing.
  } else {
    fprintf(stderr, " at '%.*s'", token->length, token->start);
  }

  fprintf(stderr, ": %s\n", message);
  parser.hadError = true;
}

static void error(const char* message) {
  errorAt(&parser.previous, message);
}

static void errorAtCurrent(const char* message) {
  errorAt(&parser.current, message);
}

static void advance() {
  parser.previous = parser.current;

  for (;;) {
    parser.current = scanToken();
    if (parser.current.type != TOKEN_ERROR) break;

    errorAtCurrent(parser.current.start);
  }
}

static void consume(TokenType type, const char* message) {
  if (parser.current.type == type) {
    advance();
    return;
  }

  errorAtCurrent(message);
}

static bool check(TokenType type) {
  return parser.current.type == type;
}

static bool match(TokenType type) {
  if (!check(type)) return false;
  advance();
  return true;
}

static void emitByte(uint8_t byte) {
  writeChunk(currentChunk(), byte, parser.previous.line);
}

static void emitBytes(uint8_t byte1, uint8_t byte2) {
  emitByte(byte1);
  emitByte(byte2);
}

static void emitLoop(int loopStart) {
  emitByte(OP_LOOP);

  int offset = currentChunk()->count - loopStart + 2;
  if (offset > UINT16_MAX) error("Loop body too large.");

  emitByte((offset >> 8) & 0xff);
  emitByte(offset & 0xff);
}

static int emitJump(uint8_t instruction) {
  emitByte(instruction);
  emitByte(0xff);
  emitByte(0xff);
  return currentChunk()->count - 2;
}

static void emitReturn() {
  emitByte(OP_NIL);
  emitByte(OP_RETURN);
}

static uint8_t makeConstant(Value value) {
  int constant = addConstant(currentChunk(), value);
  if (constant > UINT8_MAX) {
    error("Too many constants in one chunk.");
    return 0;
  }

  return (uint8_t)constant;
}

// ch14q2: picks OP_CONSTANT or OP_CONSTANT_LONG
static void emitConstant(Value value) {
  int index = currentChunk()->constants.count;
  if (index > 0xffffff) {
    error("Too many constants in one chunk.");
    return;
  }
  writeConstant(currentChunk(), value, parser.previous.line);
}

static void patchJump(int offset) {
  // -2 to adjust for the bytecode for the jump offset itself.
  int jump = currentChunk()->count - offset - 2;

  if (jump > UINT16_MAX) {
    error("Too much code to jump over.");
  }

  currentChunk()->code[offset] = (jump >> 8) & 0xff;
  currentChunk()->code[offset + 1] = jump & 0xff;
}

static void addLocal(Token name, bool isConst);

static void initCompiler(Compiler* compiler, FunctionType type) {
  compiler->enclosing = current;
  compiler->function = NULL;
  compiler->type = type;
  compiler->locals = NULL;        // ch22q4
  compiler->localCapacity = 0;
  compiler->localCount = 0;
  compiler->scopeDepth = 0;
  initTable(&compiler->localNames); // ch22q1
  initTable(&compiler->stringConstants); // ch21q1
  compiler->loopStart = -1;         // ch23q2
  compiler->loopScopeDepth = 0;
  compiler->function = newFunction();
  current = compiler;
  if (type != TYPE_SCRIPT) {
    current->function->name = copyString(parser.previous.start,
                                         parser.previous.length);
  }

  // slot 0 belongs to the callee; "" can't be named (ch22q4: grows locals)
  Token name;
  name.type = TOKEN_IDENTIFIER;
  name.start = "";
  name.length = 0;
  name.line = parser.previous.line;
  addLocal(name, false);
  current->locals[0].depth = 0;
}

// ch22q1, ch22q4
static void freeCompiler(Compiler* compiler) {
  FREE_ARRAY(Local, compiler->locals, compiler->localCapacity);
  freeTable(&compiler->localNames);
  freeTable(&compiler->stringConstants); // ch21q1
}

static ObjFunction* endCompiler() {
  emitReturn();
  ObjFunction* function = current->function;

#ifdef DEBUG_PRINT_CODE
  if (!parser.hadError) {
    // ch19q2: name may lack a terminator, so copy it out
    char name[256] = "<script>";
    if (function->name != NULL) {
      snprintf(name, sizeof(name), "%.*s", function->name->length,
               function->name->chars);
    }
    disassembleChunk(currentChunk(), name);
  }
#endif

  freeCompiler(current); // ch22q1, ch22q4
  current = current->enclosing;
  return function;
}

static void beginScope() {
  current->scopeDepth++;
}

// drop the newest local from the compiler; emits no code (ch25q2)
static void forgetLocal() {
  // ch22q1: name goes back to the local it shadowed
  Local* local = &current->locals[current->localCount - 1];
  if (local->shadowed == -1) {
    tableDelete(&current->localNames, OBJ_VAL(local->key));
  } else {
    tableSet(&current->localNames, OBJ_VAL(local->key),
             NUMBER_VAL(local->shadowed));
  }
  current->localCount--;
}

static void endScope() {
  current->scopeDepth--;

  while (current->localCount > 0 &&
         current->locals[current->localCount - 1].depth >
            current->scopeDepth) {
    if (current->locals[current->localCount - 1].isCaptured) {
      emitByte(OP_CLOSE_UPVALUE);
    } else {
      emitByte(OP_POP);
    }
    forgetLocal();
  }
}

static void expression();
static void statement();
static void declaration();
static ParseRule* getRule(TokenType type);
static void parsePrecedence(Precedence precedence);

// ch21q1: reuse the slot if this name already has one
// ch21q2 took over globals, so unused until ch27 properties
__attribute__((unused)) static uint8_t identifierConstant(Token* name) {
  ObjString* string = copyString(name->start, name->length);
  Value indexValue;

  if (tableGet(&current->stringConstants, OBJ_VAL(string), &indexValue)) {
    return (uint8_t)AS_NUMBER(indexValue);
  }

  uint8_t index = makeConstant(OBJ_VAL(string));
  tableSet(&current->stringConstants, OBJ_VAL(string), NUMBER_VAL((double)index));
  return index;
}

// ch21q2: give each global name a slot the first time it's seen
static uint8_t globalIdentifier(Token* name) {
  ObjString* string = copyString(name->start, name->length);
  Value indexValue;

  if (tableGet(&vm.globalNames, OBJ_VAL(string), &indexValue)) {
    return (uint8_t)AS_NUMBER(indexValue);
  }

  if (vm.globalValues.count > UINT8_MAX) {
    error("Too many global variables.");
    return 0;
  }

  // ch26: the name isn't reachable until it's in globalNames, and both
  // writes below can trigger a collection
  push(OBJ_VAL(string));
  uint8_t index = (uint8_t)vm.globalValues.count;
  writeValueArray(&vm.globalValues, UNDEFINED_VAL);
  tableSet(&vm.globalNames, OBJ_VAL(string), NUMBER_VAL((double)index));
  pop();
  return index;
}

// ch22q1: hash lookup instead of a linear scan
static int findLocal(Compiler* compiler, Token* name) {
  if (compiler->localCount == 0) return -1;

  ObjString* key = copyString(name->start, name->length);
  Value index;
  if (!tableGet(&compiler->localNames, OBJ_VAL(key), &index)) return -1;
  return (int)AS_NUMBER(index);
}

static int resolveLocal(Compiler* compiler, Token* name) {
  int i = findLocal(compiler, name); // ch22q1
  if (i != -1 && compiler->locals[i].depth == -1) {
    error("Can't read local variable in its own initializer.");
  }
  return i;
}

static int addUpvalue(Compiler* compiler, uint8_t index,
                      bool isLocal, bool isConst) {
  int upvalueCount = compiler->function->upvalueCount;

  for (int i = 0; i < upvalueCount; i++) {
    Upvalue* upvalue = &compiler->upvalues[i];
    if (upvalue->index == index && upvalue->isLocal == isLocal) {
      return i;
    }
  }

  if (upvalueCount == UINT8_COUNT) {
    error("Too many closure variables in function.");
    return 0;
  }

  compiler->upvalues[upvalueCount].isLocal = isLocal;
  compiler->upvalues[upvalueCount].index = index;
  compiler->upvalues[upvalueCount].isConst = isConst; // ch22q3
  return compiler->function->upvalueCount++;
}

static int resolveUpvalue(Compiler* compiler, Token* name) {
  if (compiler->enclosing == NULL) return -1;

  int local = resolveLocal(compiler->enclosing, name);
  if (local != -1) {
    // ch22q4: locals can go past 255, but the capture operand is a byte
    if (local > UINT8_MAX) {
      error("Can't capture a local variable past slot 255.");
      return -1;
    }
    compiler->enclosing->locals[local].isCaptured = true;
    return addUpvalue(compiler, (uint8_t)local, true,
                      compiler->enclosing->locals[local].isConst);
  }

  int upvalue = resolveUpvalue(compiler->enclosing, name);
  if (upvalue != -1) {
    return addUpvalue(compiler, (uint8_t)upvalue, false,
                      compiler->enclosing->upvalues[upvalue].isConst);
  }

  return -1;
}

static void addLocal(Token name, bool isConst) {
  if (current->localCount == MAX_LOCALS) { // ch22q4
    error("Too many local variables in function.");
    return;
  }

  // ch22q4: grow instead of stopping at 256
  if (current->localCount == current->localCapacity) {
    int oldCapacity = current->localCapacity;
    current->localCapacity = GROW_CAPACITY(oldCapacity);
    current->locals = GROW_ARRAY(Local, current->locals,
                                 oldCapacity, current->localCapacity);
  }

  int index = current->localCount++;
  Local* local = &current->locals[index];
  local->name = name;
  local->depth = -1;
  local->isConst = isConst; // ch22q3
  local->isCaptured = false;
  local->key = NULL; // copyString can run the GC, which marks this

  // ch22q1: remember what this shadows, then point the name here
  local->key = copyString(name.start, name.length);
  Value older;
  local->shadowed = tableGet(&current->localNames, OBJ_VAL(local->key),
                             &older) ? (int)AS_NUMBER(older) : -1;
  tableSet(&current->localNames, OBJ_VAL(local->key), NUMBER_VAL(index));
}

static void declareVariable(bool isConst) {
  if (current->scopeDepth == 0) return;

  Token* name = &parser.previous;
  // ch22q1: only the newest local with this name can clash
  int i = findLocal(current, name);
  if (i != -1 && current->locals[i].depth == current->scopeDepth) {
    error("Already a variable with this name in this scope.");
  }

  addLocal(*name, isConst);
}

static uint8_t parseVariable(const char* errorMessage, bool isConst) {
  consume(TOKEN_IDENTIFIER, errorMessage);

  declareVariable(isConst); // ch22q3
  if (current->scopeDepth > 0) return 0;

  return globalIdentifier(&parser.previous); // ch21q2
}

static void markInitialized() {
  if (current->scopeDepth == 0) return;
  current->locals[current->localCount - 1].depth =
      current->scopeDepth;
}

static void defineVariable(uint8_t global) {
  if (current->scopeDepth > 0) {
    markInitialized();
    return;
  }

  emitBytes(OP_DEFINE_GLOBAL, global);
}

static uint8_t argumentList() {
  uint8_t argCount = 0;
  if (!check(TOKEN_RIGHT_PAREN)) {
    do {
      expression();
      if (argCount == 255) {
        error("Can't have more than 255 arguments.");
      }
      argCount++;
    } while (match(TOKEN_COMMA));
  }
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after arguments.");
  return argCount;
}

static void and_(bool canAssign) {
  int endJump = emitJump(OP_JUMP_IF_FALSE);

  emitByte(OP_POP);
  parsePrecedence(PREC_AND);

  patchJump(endJump);
}

static void binary(bool canAssign) {
  TokenType operatorType = parser.previous.type;
  ParseRule* rule = getRule(operatorType);
  parsePrecedence((Precedence)(rule->precedence + 1));

  switch (operatorType) {
    case TOKEN_BANG_EQUAL:    emitBytes(OP_EQUAL, OP_NOT); break;
    case TOKEN_EQUAL_EQUAL:   emitByte(OP_EQUAL); break;
    case TOKEN_GREATER:       emitByte(OP_GREATER); break;
    case TOKEN_GREATER_EQUAL: emitBytes(OP_LESS, OP_NOT); break;
    case TOKEN_LESS:          emitByte(OP_LESS); break;
    case TOKEN_LESS_EQUAL:    emitBytes(OP_GREATER, OP_NOT); break;
    case TOKEN_PLUS:          emitByte(OP_ADD); break;
    case TOKEN_MINUS:         emitByte(OP_SUBTRACT); break;
    case TOKEN_STAR:          emitByte(OP_MULTIPLY); break;
    case TOKEN_SLASH:         emitByte(OP_DIVIDE); break;
    default: return; // Unreachable.
  }
}

static void call(bool canAssign) {
  uint8_t argCount = argumentList();
  emitBytes(OP_CALL, argCount);
}

static void literal(bool canAssign) {
  switch (parser.previous.type) {
    case TOKEN_FALSE: emitByte(OP_FALSE); break;
    case TOKEN_NIL: emitByte(OP_NIL); break;
    case TOKEN_TRUE: emitByte(OP_TRUE); break;
    default: return; // Unreachable.
  }
}

static void grouping(bool canAssign) {
  expression();
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after expression.");
}

static void number(bool canAssign) {
  double value = strtod(parser.previous.start, NULL);
  emitConstant(NUMBER_VAL(value));
}

static void or_(bool canAssign) {
  int elseJump = emitJump(OP_JUMP_IF_FALSE);
  int endJump = emitJump(OP_JUMP);

  patchJump(elseJump);
  emitByte(OP_POP);

  parsePrecedence(PREC_OR);
  patchJump(endJump);
}

// ch17q3: cond ? then : else, jumps like an if (ch23)
static void conditional(bool canAssign) {
  int elseJump = emitJump(OP_JUMP_IF_FALSE);
  emitByte(OP_POP);

  // then: anything goes between ? and :
  expression();
  consume(TOKEN_COLON, "Expect ':' after then branch of conditional.");
  int endJump = emitJump(OP_JUMP);

  patchJump(elseJump);
  emitByte(OP_POP);
  // else: same precedence, so it's right-associative
  parsePrecedence(PREC_CONDITIONAL);
  patchJump(endJump);
}

static void string(bool canAssign) {
  // ch19q2: literal points at source, no copy
  emitConstant(OBJ_VAL(makeString(false, parser.previous.start + 1,
                                  parser.previous.length - 2)));
}

// ch22q4: one byte if it fits, else the 24-bit form
static void emitLocal(uint8_t op, uint8_t longOp, int slot) {
  if (slot <= UINT8_MAX) {
    emitBytes(op, (uint8_t)slot);
    return;
  }
  emitByte(longOp);
  emitByte((uint8_t)(slot & 0xff));
  emitByte((uint8_t)((slot >> 8) & 0xff));
  emitByte((uint8_t)((slot >> 16) & 0xff));
}

static void namedVariable(Token name, bool canAssign) {
  bool isConst; // ch22q3
  int arg = resolveLocal(current, &name);
  bool isLocal = arg != -1;
  bool isUpvalue = false;
  if (isLocal) {
    isConst = current->locals[arg].isConst;
  } else if ((arg = resolveUpvalue(current, &name)) != -1) {
    isUpvalue = true;
    isConst = current->upvalues[arg].isConst; // ch22q3
  } else {
    arg = globalIdentifier(&name); // ch21q2
    isConst = vm.globalConst[arg];
  }

  if (canAssign && match(TOKEN_EQUAL)) {
    if (isConst) errorAt(&name, "Can't assign to a const variable."); // ch22q3
    expression();
    if (isLocal) {
      emitLocal(OP_SET_LOCAL, OP_SET_LOCAL_LONG, arg); // ch22q4
    } else if (isUpvalue) {
      emitBytes(OP_SET_UPVALUE, (uint8_t)arg);
    } else {
      emitBytes(OP_SET_GLOBAL, (uint8_t)arg);
    }
  } else {
    if (isLocal) {
      emitLocal(OP_GET_LOCAL, OP_GET_LOCAL_LONG, arg); // ch22q4
    } else if (isUpvalue) {
      emitBytes(OP_GET_UPVALUE, (uint8_t)arg);
    } else {
      emitBytes(OP_GET_GLOBAL, (uint8_t)arg);
    }
  }
}

static void variable(bool canAssign) {
  namedVariable(parser.previous, canAssign);
}

static void unary(bool canAssign) {
  TokenType operatorType = parser.previous.type;

  // Compile the operand.
  parsePrecedence(PREC_UNARY);

  // Emit the operator instruction.
  switch (operatorType) {
    case TOKEN_BANG: emitByte(OP_NOT); break;
    case TOKEN_MINUS: emitByte(OP_NEGATE); break;
    default: return; // Unreachable.
  }
}

ParseRule rules[] = {
  [TOKEN_LEFT_PAREN]      = {grouping, call,   PREC_CALL},
  [TOKEN_RIGHT_PAREN]     = {NULL,     NULL,   PREC_NONE},
  [TOKEN_LEFT_BRACE]      = {NULL,     NULL,   PREC_NONE},
  [TOKEN_RIGHT_BRACE]     = {NULL,     NULL,   PREC_NONE},
  [TOKEN_COMMA]           = {NULL,     NULL,   PREC_NONE},
  [TOKEN_DOT]             = {NULL,     NULL,   PREC_NONE},
  [TOKEN_MINUS]           = {unary,    binary, PREC_TERM},
  [TOKEN_PLUS]            = {NULL,     binary, PREC_TERM},
  [TOKEN_SEMICOLON]       = {NULL,     NULL,   PREC_NONE},
  [TOKEN_QUESTION]        = {NULL,     conditional, PREC_CONDITIONAL}, // ch17q3
  [TOKEN_COLON]           = {NULL,     NULL,   PREC_NONE},        // ch17q3
  [TOKEN_SLASH]           = {NULL,     binary, PREC_FACTOR},
  [TOKEN_STAR]            = {NULL,     binary, PREC_FACTOR},
  [TOKEN_BANG]            = {unary,    NULL,   PREC_NONE},
  [TOKEN_BANG_EQUAL]      = {NULL,     binary, PREC_EQUALITY},
  [TOKEN_EQUAL]           = {NULL,     NULL,   PREC_NONE},
  [TOKEN_EQUAL_EQUAL]     = {NULL,     binary, PREC_EQUALITY},
  [TOKEN_GREATER]         = {NULL,     binary, PREC_COMPARISON},
  [TOKEN_GREATER_EQUAL]   = {NULL,     binary, PREC_COMPARISON},
  [TOKEN_LESS]            = {NULL,     binary, PREC_COMPARISON},
  [TOKEN_LESS_EQUAL]      = {NULL,     binary, PREC_COMPARISON},
  [TOKEN_IDENTIFIER]      = {variable, NULL,   PREC_NONE},
  [TOKEN_STRING]          = {string,   NULL,   PREC_NONE},
  [TOKEN_NUMBER]          = {number,   NULL,   PREC_NONE},
  [TOKEN_AND]             = {NULL,     and_,   PREC_AND},
  [TOKEN_CLASS]           = {NULL,     NULL,   PREC_NONE},
  [TOKEN_CONST]           = {NULL,     NULL,   PREC_NONE}, // ch22q3
  [TOKEN_SWITCH]          = {NULL,     NULL,   PREC_NONE}, // ch23q1
  [TOKEN_CASE]            = {NULL,     NULL,   PREC_NONE}, // ch23q1
  [TOKEN_DEFAULT]         = {NULL,     NULL,   PREC_NONE}, // ch23q1
  [TOKEN_CONTINUE]        = {NULL,     NULL,   PREC_NONE}, // ch23q2
  [TOKEN_REPEAT]          = {NULL,     NULL,   PREC_NONE}, // ch23q3
  [TOKEN_ELSE]            = {NULL,     NULL,   PREC_NONE},
  [TOKEN_FALSE]           = {literal,  NULL,   PREC_NONE},
  [TOKEN_FOR]             = {NULL,     NULL,   PREC_NONE},
  [TOKEN_FUN]             = {NULL,     NULL,   PREC_NONE},
  [TOKEN_IF]              = {NULL,     NULL,   PREC_NONE},
  [TOKEN_NIL]             = {literal,  NULL,   PREC_NONE},
  [TOKEN_OR]              = {NULL,     or_,    PREC_OR},
  [TOKEN_PRINT]           = {NULL,     NULL,   PREC_NONE},
  [TOKEN_RETURN]          = {NULL,     NULL,   PREC_NONE},
  [TOKEN_SUPER]           = {NULL,     NULL,   PREC_NONE},
  [TOKEN_THIS]            = {NULL,     NULL,   PREC_NONE},
  [TOKEN_TRUE]            = {literal,  NULL,   PREC_NONE},
  [TOKEN_VAR]             = {NULL,     NULL,   PREC_NONE},
  [TOKEN_WHILE]           = {NULL,     NULL,   PREC_NONE},
  [TOKEN_ERROR]           = {NULL,     NULL,   PREC_NONE},
  [TOKEN_EOF]             = {NULL,     NULL,   PREC_NONE},
};

static void parsePrecedence(Precedence precedence) {
  advance();
  ParseFn prefixRule = getRule(parser.previous.type)->prefix;
  if (prefixRule == NULL) {
    error("Expect expression.");
    return;
  }

  bool canAssign = precedence <= PREC_ASSIGNMENT;
  prefixRule(canAssign);

  while (precedence <= getRule(parser.current.type)->precedence) {
    advance();
    ParseFn infixRule = getRule(parser.previous.type)->infix;
    infixRule(canAssign);
  }

  if (canAssign && match(TOKEN_EQUAL)) {
    error("Invalid assignment target.");
  }
}

static ParseRule* getRule(TokenType type) {
  return &rules[type];
}

static void expression() {
  parsePrecedence(PREC_ASSIGNMENT);
}

static void block() {
  while (!check(TOKEN_RIGHT_BRACE) && !check(TOKEN_EOF)) {
    declaration();
  }

  consume(TOKEN_RIGHT_BRACE, "Expect '}' after block.");
}

static void function(FunctionType type) {
  Compiler compiler;
  initCompiler(&compiler, type);
  beginScope();

  consume(TOKEN_LEFT_PAREN, "Expect '(' after function name.");
  if (!check(TOKEN_RIGHT_PAREN)) {
    do {
      current->function->arity++;
      if (current->function->arity > 255) {
        errorAtCurrent("Can't have more than 255 parameters.");
      }
      uint8_t constant = parseVariable("Expect parameter name.", false);
      defineVariable(constant);
    } while (match(TOKEN_COMMA));
  }
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after parameters.");
  consume(TOKEN_LEFT_BRACE, "Expect '{' before function body.");
  block();

  ObjFunction* function = endCompiler();
  // ch25q1: only wrap functions that capture something
  if (function->upvalueCount == 0) {
    emitConstant(OBJ_VAL(function)); // ch14q2: long form if needed
    return;
  }

  emitBytes(OP_CLOSURE, makeConstant(OBJ_VAL(function)));

  for (int i = 0; i < function->upvalueCount; i++) {
    emitByte(compiler.upvalues[i].isLocal ? 1 : 0);
    emitByte(compiler.upvalues[i].index);
  }
}

static void funDeclaration() {
  uint8_t global = parseVariable("Expect function name.", false);
  // ch22q3: a global's latest declaration decides
  if (current->scopeDepth == 0) vm.globalConst[global] = false;
  markInitialized();
  function(TYPE_FUNCTION);
  defineVariable(global);
}

static void varDeclaration(bool isConst) {
  uint8_t global = parseVariable("Expect variable name.", isConst);
  // ch22q3: a global's latest declaration decides
  if (current->scopeDepth == 0) vm.globalConst[global] = isConst;

  if (match(TOKEN_EQUAL)) {
    expression();
  } else if (isConst) {
    error("Expect '=' after const variable name."); // ch22q3
  } else {
    emitByte(OP_NIL);
  }
  consume(TOKEN_SEMICOLON,
          "Expect ';' after variable declaration.");

  defineVariable(global);
}

static void expressionStatement() {
  expression();
  consume(TOKEN_SEMICOLON, "Expect ';' after expression.");
  emitByte(OP_POP);
}

static void forStatement() {
  beginScope();
  consume(TOKEN_LEFT_PAREN, "Expect '(' after 'for'.");
  int loopVar = -1; // ch25q2: slot of the loop variable, if any
  if (match(TOKEN_SEMICOLON)) {
    // No initializer.
  } else if (match(TOKEN_VAR)) {
    varDeclaration(false); // ch22q3
    loopVar = current->localCount - 1;
  } else {
    expressionStatement();
  }

  int loopStart = currentChunk()->count;
  int exitJump = -1;
  if (!match(TOKEN_SEMICOLON)) {
    expression();
    consume(TOKEN_SEMICOLON, "Expect ';' after loop condition.");

    // Jump out of the loop if the condition is false.
    exitJump = emitJump(OP_JUMP_IF_FALSE);
    emitByte(OP_POP); // Condition.
  }

  if (!match(TOKEN_RIGHT_PAREN)) {
    int bodyJump = emitJump(OP_JUMP);
    int incrementStart = currentChunk()->count;
    expression();
    emitByte(OP_POP);
    consume(TOKEN_RIGHT_PAREN, "Expect ')' after for clauses.");

    emitLoop(loopStart);
    loopStart = incrementStart;
    patchJump(bodyJump);
  }

  // ch23q2: continue goes to the increment (or condition)
  int outerStart = current->loopStart;
  int outerDepth = current->loopScopeDepth;

  if (loopVar == -1) {
    current->loopStart = loopStart;
    current->loopScopeDepth = current->scopeDepth;

    statement();
    emitLoop(loopStart);
  } else {
    // ch25q2: each iteration gets its own copy of the loop variable, so
    // closures made in the body capture that iteration's value.
    //
    //   enter:  copy = loopVar             (fresh local, body uses it)
    //           body
    //           jump next
    //   next:   loopVar = copy             (keep body's changes)
    //           pop copy (close it if captured)
    //           jump increment/condition
    //
    // next sits before the body so it and continue can both jump back to it.
    int enterJump = emitJump(OP_JUMP);

    int next = currentChunk()->count;
    int copy = current->localCount; // slot the copy will get
    emitLocal(OP_GET_LOCAL, OP_GET_LOCAL_LONG, copy);
    emitLocal(OP_SET_LOCAL, OP_SET_LOCAL_LONG, loopVar);
    emitByte(OP_POP);
    // whether the copy is captured isn't known until the body is
    // compiled, so patch this byte afterward
    int closeCopy = currentChunk()->count;
    emitByte(OP_POP);
    emitLoop(loopStart);

    patchJump(enterJump);
    beginScope();
    Token name = current->locals[loopVar].name;
    emitLocal(OP_GET_LOCAL, OP_GET_LOCAL_LONG, loopVar);
    addLocal(name, false); // shadows the loop variable in the body
    markInitialized();

    // continue pops body locals, then runs the copy-back
    current->loopStart = next;
    current->loopScopeDepth = current->scopeDepth;

    statement();
    emitLoop(next);

    if (current->locals[copy].isCaptured) {
      currentChunk()->code[closeCopy] = OP_CLOSE_UPVALUE;
    }
    // the copy is popped at next, so only the compiler forgets it here
    forgetLocal();
    current->scopeDepth--;
  }

  current->loopStart = outerStart; // ch23q2
  current->loopScopeDepth = outerDepth;

  if (exitJump != -1) {
    patchJump(exitJump);
    emitByte(OP_POP); // Condition.
  }

  endScope();
}

static void ifStatement() {
  consume(TOKEN_LEFT_PAREN, "Expect '(' after 'if'.");
  expression();
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after condition.");

  int thenJump = emitJump(OP_JUMP_IF_FALSE);
  emitByte(OP_POP);
  statement();

  int elseJump = emitJump(OP_JUMP);

  patchJump(thenJump);
  emitByte(OP_POP);

  if (match(TOKEN_ELSE)) statement();
  patchJump(elseJump);
}

static void printStatement() {
  expression();
  consume(TOKEN_SEMICOLON, "Expect ';' after value.");
  emitByte(OP_PRINT);
}

static void returnStatement() {
  if (current->type == TYPE_SCRIPT) {
    error("Can't return from top-level code.");
  }

  if (match(TOKEN_SEMICOLON)) {
    emitReturn();
  } else {
    expression();
    consume(TOKEN_SEMICOLON, "Expect ';' after return value.");
    emitByte(OP_RETURN);
  }
}

static void whileStatement() {
  int loopStart = currentChunk()->count;
  consume(TOKEN_LEFT_PAREN, "Expect '(' after 'while'.");
  expression();
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after condition.");

  int exitJump = emitJump(OP_JUMP_IF_FALSE);
  emitByte(OP_POP);

  // ch23q2: continue goes back to the condition
  int outerStart = current->loopStart;
  int outerDepth = current->loopScopeDepth;
  current->loopStart = loopStart;
  current->loopScopeDepth = current->scopeDepth;

  statement();
  emitLoop(loopStart);

  current->loopStart = outerStart; // ch23q2
  current->loopScopeDepth = outerDepth;

  patchJump(exitJump);
  emitByte(OP_POP);
}

// ch23q1, ch23q3: a local the user can't name ("" is no identifier)
static int addHiddenLocal() {
  Token name;
  name.type = TOKEN_IDENTIFIER;
  name.start = "";
  name.length = 0;
  name.line = parser.previous.line;
  addLocal(name, false);
  markInitialized();
  return current->localCount - 1;
}

// ch23q2
static void continueStatement() {
  if (current->loopStart == -1) {
    error("Can't use 'continue' outside of a loop.");
  }
  consume(TOKEN_SEMICOLON, "Expect ';' after 'continue'.");

  // pop the loop body's locals; the compiler still sees them
  for (int i = current->localCount - 1;
       i >= 0 && current->locals[i].depth > current->loopScopeDepth;
       i--) {
    emitByte(current->locals[i].isCaptured ? OP_CLOSE_UPVALUE : OP_POP);
  }

  if (current->loopStart != -1) emitLoop(current->loopStart);
}

#define MAX_CASES 256 // ch23q1

// ch23q1: statements up to the next case, default, or }
static void caseBody() {
  while (!check(TOKEN_CASE) && !check(TOKEN_DEFAULT) &&
         !check(TOKEN_RIGHT_BRACE) && !check(TOKEN_EOF)) {
    statement();
  }
}

// ch23q1
static void switchStatement() {
  beginScope();
  consume(TOKEN_LEFT_PAREN, "Expect '(' after 'switch'.");
  expression();
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after switch value.");
  int value = addHiddenLocal(); // keeps local slots right
  consume(TOKEN_LEFT_BRACE, "Expect '{' before switch cases.");

  int endJumps[MAX_CASES];
  int caseCount = 0;
  bool sawDefault = false;

  // keep parsing after a misplaced case/default, so errors don't cascade
  while (!check(TOKEN_RIGHT_BRACE) && !check(TOKEN_EOF)) {
    if (match(TOKEN_CASE)) {
      if (sawDefault) error("Can't have a case after the default case.");
      emitLocal(OP_GET_LOCAL, OP_GET_LOCAL_LONG, value);
      expression();
      consume(TOKEN_COLON, "Expect ':' after case value.");
      emitByte(OP_EQUAL);

      int nextCase = emitJump(OP_JUMP_IF_FALSE);
      emitByte(OP_POP);
      caseBody();

      if (caseCount == MAX_CASES) {
        error("Too many cases in switch statement.");
      } else {
        endJumps[caseCount++] = emitJump(OP_JUMP);
      }

      patchJump(nextCase);
      emitByte(OP_POP);
    } else if (match(TOKEN_DEFAULT)) {
      if (sawDefault) error("Can't have more than one default case.");
      sawDefault = true;
      consume(TOKEN_COLON, "Expect ':' after 'default'.");
      caseBody();
    } else {
      errorAtCurrent("Expect 'case' or 'default' in switch.");
      break;
    }
  }

  consume(TOKEN_RIGHT_BRACE, "Expect '}' after switch cases.");

  for (int i = 0; i < caseCount; i++) patchJump(endJumps[i]);
  endScope(); // pops the switch value
}

// ch23q3: repeat (count) statement -- runs body count times
static void repeatStatement() {
  beginScope();
  consume(TOKEN_LEFT_PAREN, "Expect '(' after 'repeat'.");
  expression();
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after repeat count.");
  int counter = addHiddenLocal();

  int checkJump = emitJump(OP_JUMP);

  // counter = counter - 1 (continue lands here)
  int decrementStart = currentChunk()->count;
  emitLocal(OP_GET_LOCAL, OP_GET_LOCAL_LONG, counter);
  emitConstant(NUMBER_VAL(1));
  emitByte(OP_SUBTRACT);
  emitLocal(OP_SET_LOCAL, OP_SET_LOCAL_LONG, counter);
  emitByte(OP_POP);

  // while counter > 0
  patchJump(checkJump);
  emitLocal(OP_GET_LOCAL, OP_GET_LOCAL_LONG, counter);
  emitConstant(NUMBER_VAL(0));
  emitByte(OP_GREATER);
  int exitJump = emitJump(OP_JUMP_IF_FALSE);
  emitByte(OP_POP);

  int outerStart = current->loopStart;
  int outerDepth = current->loopScopeDepth;
  current->loopStart = decrementStart;
  current->loopScopeDepth = current->scopeDepth;

  statement();
  emitLoop(decrementStart);

  current->loopStart = outerStart;
  current->loopScopeDepth = outerDepth;

  patchJump(exitJump);
  emitByte(OP_POP);
  endScope(); // pops the counter
}

static void synchronize() {
  parser.panicMode = false;

  while (parser.current.type != TOKEN_EOF) {
    if (parser.previous.type == TOKEN_SEMICOLON) return;
    switch (parser.current.type) {
      case TOKEN_CLASS:
      case TOKEN_CONST: // ch22q3
      case TOKEN_SWITCH: // ch23q1
      case TOKEN_CONTINUE: // ch23q2
      case TOKEN_REPEAT: // ch23q3
      case TOKEN_FUN:
      case TOKEN_VAR:
      case TOKEN_FOR:
      case TOKEN_IF:
      case TOKEN_WHILE:
      case TOKEN_PRINT:
      case TOKEN_RETURN:
        return;

      default:
        ; // Do nothing.
    }

    advance();
  }
}

static void declaration() {
  if (match(TOKEN_FUN)) {
    funDeclaration();
  } else if (match(TOKEN_VAR)) {
    varDeclaration(false);
  } else if (match(TOKEN_CONST)) {
    varDeclaration(true); // ch22q3
  } else {
    statement();
  }

  if (parser.panicMode) synchronize();
}

static void statement() {
  if (match(TOKEN_PRINT)) {
    printStatement();
  } else if (match(TOKEN_FOR)) {
    forStatement();
  } else if (match(TOKEN_IF)) {
    ifStatement();
  } else if (match(TOKEN_RETURN)) {
    returnStatement();
  } else if (match(TOKEN_WHILE)) {
    whileStatement();
  } else if (match(TOKEN_SWITCH)) {
    switchStatement(); // ch23q1
  } else if (match(TOKEN_CONTINUE)) {
    continueStatement(); // ch23q2
  } else if (match(TOKEN_REPEAT)) {
    repeatStatement(); // ch23q3
  } else if (match(TOKEN_LEFT_BRACE)) {
    beginScope();
    block();
    endScope();
  } else {
    expressionStatement();
  }
}

ObjFunction* compile(const char* source) {
  initScanner(source);

  parser.hadError = false;
  parser.panicMode = false;

  Compiler compiler;
  initCompiler(&compiler, TYPE_SCRIPT);

  advance();

  while (!match(TOKEN_EOF)) {
    declaration();
  }

  ObjFunction* function = endCompiler();
  return parser.hadError ? NULL : function;
}

void markCompilerRoots() {
  Compiler* compiler = current;
  while (compiler != NULL) {
    markObject((Obj*)compiler->function);
    // ch21q1, ch22q1: per-compiler name tables hold strings too
    markTable(&compiler->localNames);
    markTable(&compiler->stringConstants);
    for (int i = 0; i < compiler->localCount; i++) {
      markObject((Obj*)compiler->locals[i].key);
    }
    compiler = compiler->enclosing;
  }
}
