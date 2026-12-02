#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "memory.h"
#include "object.h"
#include "table.h"
#include "value.h"
#include "vm.h"

#define ALLOCATE_OBJ(type, objectType) \
    (type*)allocateObject(sizeof(type), objectType)

static Obj* allocateObject(size_t size, ObjType type) {
  // ch26q3: bump-allocated from the copying collector's heap
  Obj* object = (Obj*)allocateHeap(size);
  object->header = (uint64_t)type << OBJ_TYPE_SHIFT; // not forwarded

#ifdef DEBUG_LOG_GC
  printf("%p allocate %zu for %d\n", (void*)object, size, type);
#endif

  return object;
}

ObjClosure* newClosure(ObjFunction* function) {
  ObjUpvalue** upvalues = ALLOCATE(ObjUpvalue*,
                                   function->upvalueCount);
  for (int i = 0; i < function->upvalueCount; i++) {
    upvalues[i] = NULL;
  }

  ObjClosure* closure = ALLOCATE_OBJ(ObjClosure, OBJ_CLOSURE);
  closure->function = function;
  closure->upvalues = upvalues;
  closure->upvalueCount = function->upvalueCount;
  return closure;
}

ObjFunction* newFunction() {
  ObjFunction* function = ALLOCATE_OBJ(ObjFunction, OBJ_FUNCTION);
  function->arity = 0;
  function->upvalueCount = 0;
  function->name = NULL;
  initChunk(&function->chunk);
  return function;
}

ObjNative* newNative(NativeFn function, int arity, const char* name) {
  ObjNative* native = ALLOCATE_OBJ(ObjNative, OBJ_NATIVE);
  native->function = function;
  native->arity = arity; // ch24q2
  native->name = name;
  return native;
}

static uint32_t hashString(const char* key, int length) {
  uint32_t hash = 2166136261u;
  for (int i = 0; i < length; i++) {
    hash ^= (uint8_t)key[i];
    hash *= 16777619;
  }
  return hash;
}

// ch19q1: struct and chars in one allocation
static ObjString* allocateString(int length) {
  ObjString* string = (ObjString*)allocateObject(
      sizeof(ObjString) + length + 1, OBJ_STRING);
  string->ownsChars = true;
  string->length = length;
  string->chars = string->storage;
  string->storage[length] = '\0';
  return string;
}

// ch19q2: copy if owned, else just point at chars
ObjString* makeString(bool ownsChars, const char* chars, int length) {
  uint32_t hash = hashString(chars, length);
  ObjString* interned = tableFindString(&vm.strings, chars, length,
                                        hash);
  if (interned != NULL) return interned;

  ObjString* string;
  if (ownsChars) {
    string = allocateString(length);
    memcpy(string->storage, chars, length);
  } else {
    string = ALLOCATE_OBJ(ObjString, OBJ_STRING);
    string->ownsChars = false;
    string->length = length;
    string->chars = chars;
  }

  string->hash = hash;

  push(OBJ_VAL(string));
  tableSet(&vm.strings, OBJ_VAL(string), NIL_VAL); // ch20q1
  pop();

  return string;
}

ObjString* copyString(const char* chars, int length) {
  return makeString(true, chars, length);
}

// ch19q1: temp buffer, must hash before interning
ObjString* concatenateStrings(ObjString* a, ObjString* b) {
  int length = a->length + b->length;
  char* chars = ALLOCATE(char, length);
  memcpy(chars, a->chars, a->length);
  memcpy(chars + a->length, b->chars, b->length);

  ObjString* result = makeString(true, chars, length);
  FREE_ARRAY(char, chars, length);
  return result;
}

ObjUpvalue* newUpvalue(Value* slot) {
  ObjUpvalue* upvalue = ALLOCATE_OBJ(ObjUpvalue, OBJ_UPVALUE);
  upvalue->closed = NIL_VAL;
  upvalue->location = slot;
  upvalue->next = NULL;
  return upvalue;
}

static void printFunction(ObjFunction* function) {
  if (function->name == NULL) {
    printf("<script>");
    return;
  }
  // ch19q2: name may point at source, no terminator
  printf("<fn %.*s>", function->name->length, function->name->chars);
}

void printObject(Value value) {
  switch (OBJ_TYPE(value)) {
    case OBJ_CLOSURE:
      printFunction(AS_CLOSURE(value)->function);
      break;
    case OBJ_FUNCTION:
      printFunction(AS_FUNCTION(value));
      break;
    case OBJ_NATIVE:
      printf("<native fn %s>", AS_NATIVE(value)->name); // ch24q2
      break;
    case OBJ_STRING:
      // ch19q2: constant strings have no terminator
      printf("%.*s", AS_STRING(value)->length, AS_CSTRING(value));
      break;
    case OBJ_UPVALUE:
      printf("upvalue");
      break;
  }
}
