#pragma once
// dti_nodes - classes of our own in the game's class tree (MtDTI, Vibed/RE/cunit_classes.md): a node made by the game's
// constructor is found by its name's hash, so data files (.pla / .sdl unit tracks) and code that walks the tree create it.
#include <cstdint>
#include <cstring>

namespace dti_nodes {

struct Node {                                 // MtDTI (sdk/MtDTI.hpp) as plain data
    void* vtable;                             // 0 the deleting destructor, 1 newInstance (thiscall on the node)
    const char* name;
    Node* next;
    Node* child;
    Node* parent;
    Node* link;
    uint32_t size_flags;
    uint32_t id;                              // MtCRC::getCRC(name)
};
static_assert(sizeof(Node) == 0x20);

constexpr uintptr_t kRoot = 0xE13FF4;         // MtDTI root

// MtDTI::MtDTI: links the node under its parent and into the hash table; the node and its name must stay where they are
inline void construct(Node* node, const char* name, Node* parent, uint32_t class_size) {
    const uintptr_t constructor = 0x8B69B0;   // usercall eax = name, edi = parent, esi = node; push size, flags; retn 8
    __asm {
        push esi
        push edi
        push 0              // flags (+0x1B): not abstract
        push class_size
        mov eax, name
        mov edi, parent
        mov esi, node
        call constructor    // retn 8
        pop edi
        pop esi
    }
}

inline Node* find(Node* node, const char* name) {   // as MtDTI::getType 0x8B6AE0: depth first, names only
    for (Node* child = node ? node->child : nullptr; child; child = child->next) {
        if (child->name && std::strcmp(child->name, name) == 0) return child;
        if (Node* found = find(child, name)) return found;
    }
    return nullptr;
}
inline Node* find(const char* name) { return find(reinterpret_cast<Node*>(kRoot), name); }

} // namespace dti_nodes
