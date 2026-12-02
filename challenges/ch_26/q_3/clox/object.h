#ifndef clox_object_h
#define clox_object_h

#include "common.h"
#include "chunk.h"
#include "value.h"

#define OBJ_TYPE(value)        (objType(AS_OBJ(value))) // ch26q3

#define IS_CLOSURE(value)      isObjType(value, OBJ_CLOSURE)
#define IS_FUNCTION(value)     isObjType(value, OBJ_FUNCTION)
#define IS_NATIVE(value)       isObjType(value, OBJ_NATIVE)
#define IS_STRING(value)       isObjType(value, OBJ_STRING)

#define AS_CLOSURE(value)      ((ObjClosure*)AS_OBJ(value))
#define AS_FUNCTION(value)     ((ObjFunction*)AS_OBJ(value))
#define AS_NATIVE(value)       ((ObjNative*)AS_OBJ(value)) // ch24q2: whole object
#define AS_STRING(value)       ((ObjString*)AS_OBJ(value))
#define AS_CSTRING(value)      (((ObjString*)AS_OBJ(value))->chars)

typedef enum {
  OBJ_CLOSURE,
  OBJ_FUNCTION,
  OBJ_NATIVE,
  OBJ_STRING,
  OBJ_UPVALUE
} ObjType;

// ch26q3: a copying collector doesn't need a mark bit or an object list.
// The header holds the type and, during a collection, a forwarding pointer
// to the object's new copy, packed into one word.
//
//   bits 0-47   forwarding address (0 = not copied yet)
//   bits 56-63  ObjType
struct Obj {
  uint64_t header;
};

#define OBJ_FORWARD_MASK ((uint64_t)0x0000ffffffffffff)
#define OBJ_TYPE_SHIFT   56

static inline ObjType objType(Obj* object) {
  return (ObjType)(object->header >> OBJ_TYPE_SHIFT);
}

static inline Obj* objForward(Obj* object) {
  return (Obj*)(uintptr_t)(object->header & OBJ_FORWARD_MASK);
}

static inline void objSetForward(Obj* object, Obj* copy) {
  object->header = (object->header & ~OBJ_FORWARD_MASK) |
                   ((uint64_t)(uintptr_t)copy & OBJ_FORWARD_MASK);
}

typedef struct {
  Obj obj;
  int arity;
  int upvalueCount;
  Chunk chunk;
  ObjString* name;
} ObjFunction;

// ch24q3: result goes in args[-1]; false means it raised a runtime error
typedef bool (*NativeFn)(int argCount, Value* args);

typedef struct {
  Obj obj;
  NativeFn function;
  int arity; // ch24q2: -1 takes any count
  const char* name; // ch24q2: for error messages
} ObjNative;

struct ObjString {
  Obj obj;
  bool ownsChars;    // ch19q2: false if chars points at source
  int length;
  uint32_t hash;
  const char* chars; // ch19q2: storage or source text
  char storage[];    // ch19q1: flexible array member
};

typedef struct ObjUpvalue {
  Obj obj;
  Value* location;
  Value closed;
  struct ObjUpvalue* next;
} ObjUpvalue;

typedef struct {
  Obj obj;
  ObjFunction* function;
  ObjUpvalue** upvalues;
  int upvalueCount;
} ObjClosure;

ObjClosure* newClosure(ObjFunction* function);
ObjFunction* newFunction();
ObjNative* newNative(NativeFn function, int arity, const char* name); // ch24q2
ObjString* makeString(bool ownsChars, const char* chars, int length); // ch19q2
ObjString* concatenateStrings(ObjString* a, ObjString* b);            // ch19q1
ObjString* copyString(const char* chars, int length);
ObjUpvalue* newUpvalue(Value* slot);
void printObject(Value value);

static inline bool isObjType(Value value, ObjType type) {
  return IS_OBJ(value) && objType(AS_OBJ(value)) == type; // ch26q3
}

#endif
