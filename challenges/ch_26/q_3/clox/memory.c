// ch26q3: Cheney's copying collector, replacing mark-sweep.
//
// Objects are bump-allocated from big HeapBlocks. A collection copies every
// reachable object into one fresh block (to-space), scanning that block
// breadth-first to copy what the copies point to, then throws away all
// the old blocks (from-space) in one go. Dead objects are never visited
// one at a time, except to free the malloc'd buffers some of them own.
//
// Because objects move, a collection may only run where no C local holds
// an object pointer. Allocation never collects; it just sets
// vm.gcPending, and the VM collects at safe points (OP_CALL and OP_LOOP,
// see vm.c). Any unbounded amount of allocation needs a loop or a call,
// so the heap can't grow without limit between safe points.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "memory.h"
#include "object.h"
#include "vm.h"

#define GC_HEAP_GROW_FACTOR 2
#define GC_MIN_NEXT (1024 * 1024)
#define HEAP_BLOCK_SIZE (256 * 1024)

struct HeapBlock {
  struct HeapBlock* next; // older blocks
  size_t capacity;
  size_t used;
  uint64_t data[];        // objects, each 8-byte aligned
};

// Side buffers (chunks, tables, closure upvalue arrays) aren't objects:
// they're owned by an object and freed with it, so plain malloc is fine.
void* reallocate(void* pointer, size_t oldSize, size_t newSize) {
  if (newSize == 0) {
    free(pointer);
    return NULL;
  }

  void* result = realloc(pointer, newSize);
  if (result == NULL) exit(1);
  return result;
}

static size_t align8(size_t size) {
  return (size + 7) & ~(size_t)7;
}

static HeapBlock* newBlock(size_t minCapacity) {
  size_t capacity = minCapacity > HEAP_BLOCK_SIZE ? minCapacity
                                                  : HEAP_BLOCK_SIZE;
  HeapBlock* block = (HeapBlock*)malloc(sizeof(HeapBlock) + capacity);
  if (block == NULL) exit(1);

  // the header stores forwarding addresses in 48 bits
  uint64_t end = (uint64_t)(uintptr_t)block + sizeof(HeapBlock) + capacity;
  if ((end & ~OBJ_FORWARD_MASK) != 0) {
    fprintf(stderr, "Heap address doesn't fit in the header.\n");
    exit(1);
  }

  block->next = NULL;
  block->capacity = capacity;
  block->used = 0;
  return block;
}

static Obj* blockObject(HeapBlock* block, size_t offset) {
  return (Obj*)((char*)block->data + offset);
}

void* allocateHeap(size_t size) {
  size = align8(size);

  HeapBlock* block = vm.heap;
  if (block == NULL || block->capacity - block->used < size) {
    // the rest of the old block is wasted until the next collection
    block = newBlock(size);
    block->next = vm.heap;
    vm.heap = block;
  }

  void* result = blockObject(block, block->used);
  block->used += size;
  vm.heapBytes += size;

#ifdef DEBUG_STRESS_GC
  vm.gcPending = true;
#endif
  if (vm.heapBytes > vm.nextGC) vm.gcPending = true;

  return result;
}

// Works on from-space objects too: copying only overwrites the low bits
// of the header, so the type and fields are still readable.
static size_t objectSize(Obj* object) {
  switch (objType(object)) {
    case OBJ_CLOSURE:  return sizeof(ObjClosure);
    case OBJ_FUNCTION: return sizeof(ObjFunction);
    case OBJ_NATIVE:   return sizeof(ObjNative);
    case OBJ_UPVALUE:  return sizeof(ObjUpvalue);
    case OBJ_STRING: {
      // ch19q1, ch19q2: only owned strings have inline chars
      ObjString* string = (ObjString*)object;
      return sizeof(ObjString) +
             (string->ownsChars ? (size_t)string->length + 1 : 0);
    }
  }
  return 0; // Unreachable.
}

// to-space for the collection in progress
static HeapBlock* toSpace = NULL;

static Obj* copyObject(Obj* object) {
  if (object == NULL) return NULL;

  Obj* forward = objForward(object);
  if (forward != NULL) return forward; // already copied

  size_t size = objectSize(object);
  Obj* copy = blockObject(toSpace, toSpace->used);
  toSpace->used += align8(size);
  memcpy(copy, object, size);
  copy->header = (uint64_t)objType(object) << OBJ_TYPE_SHIFT;

  // pointers from an object into itself have to follow it
  switch (objType(copy)) {
    case OBJ_STRING: {
      ObjString* string = (ObjString*)copy;
      if (string->ownsChars) string->chars = string->storage;
      break;
    }
    case OBJ_UPVALUE: {
      ObjUpvalue* old = (ObjUpvalue*)object;
      ObjUpvalue* upvalue = (ObjUpvalue*)copy;
      if (old->location == &old->closed) {
        upvalue->location = &upvalue->closed;
      }
      break;
    }
    default:
      break;
  }

#ifdef DEBUG_LOG_GC
  printf("%p copy to %p ", (void*)object, (void*)copy);
  printValue(OBJ_VAL(copy));
  printf("\n");
#endif

  objSetForward(object, copy);
  return copy;
}

static Value copyValue(Value value) {
  if (!IS_OBJ(value)) return value;
  return OBJ_VAL(copyObject(AS_OBJ(value)));
}

static void copyArray(ValueArray* array) {
  for (int i = 0; i < array->count; i++) {
    array->values[i] = copyValue(array->values[i]);
  }
}

static void copyTable(Table* table) {
  for (int i = 0; i < table->capacity; i++) {
    Entry* entry = &table->entries[i];
    entry->key = copyValue(entry->key); // ch20q1: keys are Values
    entry->value = copyValue(entry->value);
  }
}

// Replaces the mark-sweep "blacken": update what a to-space object
// points to, copying those objects if they haven't been already.
static void scanObject(Obj* object) {
  switch (objType(object)) {
    case OBJ_CLOSURE: {
      ObjClosure* closure = (ObjClosure*)object;
      closure->function = (ObjFunction*)copyObject((Obj*)closure->function);
      for (int i = 0; i < closure->upvalueCount; i++) {
        closure->upvalues[i] =
            (ObjUpvalue*)copyObject((Obj*)closure->upvalues[i]);
      }
      break;
    }
    case OBJ_FUNCTION: {
      ObjFunction* function = (ObjFunction*)object;
      function->name = (ObjString*)copyObject((Obj*)function->name);
      copyArray(&function->chunk.constants);
      break;
    }
    case OBJ_UPVALUE: {
      ObjUpvalue* upvalue = (ObjUpvalue*)object;
      upvalue->closed = copyValue(upvalue->closed);
      upvalue->next = (ObjUpvalue*)copyObject((Obj*)upvalue->next);
      break;
    }
    case OBJ_NATIVE: // ch24q2: name is a C string
    case OBJ_STRING:
      break;
  }
}

static void copyRoots() {
  for (Value* slot = vm.stack; slot < vm.stackTop; slot++) {
    *slot = copyValue(*slot);
  }

  for (int i = 0; i < vm.frameCount; i++) {
    CallFrame* frame = &vm.frames[i];
    frame->closure = (ObjClosure*)copyObject((Obj*)frame->closure);
    frame->function = (ObjFunction*)copyObject((Obj*)frame->function);
  }

  // the rest of the open list is reached through each upvalue's next
  vm.openUpvalues = (ObjUpvalue*)copyObject((Obj*)vm.openUpvalues);

  // ch21q2: globals live in a name table plus a value array
  copyTable(&vm.globalNames);
  copyArray(&vm.globalValues);
}

// vm.strings doesn't keep strings alive: point surviving keys at their
// copies and turn dead ones into tombstones.
static void updateWeakStrings() {
  for (int i = 0; i < vm.strings.capacity; i++) {
    Entry* entry = &vm.strings.entries[i];
    if (!IS_OBJ(entry->key)) continue;

    Obj* copy = objForward(AS_OBJ(entry->key));
    if (copy != NULL) {
      entry->key = OBJ_VAL(copy);
    } else {
      entry->key = EMPTY_VAL; // same tombstone as tableDelete()
      entry->value = BOOL_VAL(true);
    }
  }
}

// What freeObject() used to do, minus the object itself, which goes away
// with its block.
static void freeSideBuffers(Obj* object) {
  switch (objType(object)) {
    case OBJ_CLOSURE: {
      ObjClosure* closure = (ObjClosure*)object;
      FREE_ARRAY(ObjUpvalue*, closure->upvalues, closure->upvalueCount);
      break;
    }
    case OBJ_FUNCTION:
      freeChunk(&((ObjFunction*)object)->chunk);
      break;
    case OBJ_NATIVE:
    case OBJ_STRING:
    case OBJ_UPVALUE:
      break;
  }
}

// Walk every object in a list of blocks; free the side buffers of the
// ones that weren't copied, then the blocks.
static void freeBlocks(HeapBlock* block) {
  while (block != NULL) {
    for (size_t offset = 0; offset < block->used;) {
      Obj* object = blockObject(block, offset);
      offset += align8(objectSize(object));
      if (objForward(object) == NULL) freeSideBuffers(object);
    }

    HeapBlock* next = block->next;
    free(block);
    block = next;
  }
}

void collectGarbage() {
#ifdef DEBUG_LOG_GC
  printf("-- gc begin\n");
  size_t before = vm.heapBytes;
#endif

  // everything live fits in the bytes used so far, so one block will do
  HeapBlock* fromSpace = vm.heap;
  toSpace = newBlock(vm.heapBytes);

  copyRoots();

  // Cheney's scan: to-space doubles as the queue of objects to visit
  for (size_t scan = 0; scan < toSpace->used;) {
    Obj* object = blockObject(toSpace, scan);
    scanObject(object);
    scan += align8(objectSize(object));
  }

  updateWeakStrings();
  freeBlocks(fromSpace);

  vm.heap = toSpace;
  vm.heapBytes = toSpace->used;
  toSpace = NULL;

  vm.nextGC = vm.heapBytes * GC_HEAP_GROW_FACTOR;
  if (vm.nextGC < GC_MIN_NEXT) vm.nextGC = GC_MIN_NEXT;
  vm.gcPending = false;

#ifdef DEBUG_LOG_GC
  printf("-- gc end\n");
  printf("   collected %zu bytes (from %zu to %zu) next at %zu\n",
         before - vm.heapBytes, before, vm.heapBytes, vm.nextGC);
#endif
}

void freeObjects() {
  freeBlocks(vm.heap); // nothing is forwarded, so every object is freed
  vm.heap = NULL;
  vm.heapBytes = 0;
}
