#ifndef AETHER_MESSAGE_REGISTRY_H
#define AETHER_MESSAGE_REGISTRY_H

#include <stdint.h>

typedef struct MessageFieldDef {
    char* name;
    int type_kind;
    // Full C type string for this field, owned by this struct.
    // Required for composite types (arrays, structs) where type_kind alone
    // is insufficient. For example, a field declared as `string[]` has
    // type_kind == TYPE_ARRAY and c_type == "const char**".
    // NULL is tolerated for backward-compat with sites that populate only
    // type_kind; consumers should fall back to a type_kind lookup in that case.
    char* c_type;
    // #3142: the field holds an owned pointer, which a message carries in
    // its heap payload (never inline) so a drop of the message releases it.
    int owned;
    struct MessageFieldDef* next;
} MessageFieldDef;

typedef struct MessageDef {
    char* name;
    int message_id;
    MessageFieldDef* fields;
    struct MessageDef* next;
} MessageDef;

typedef struct MessageRegistry {
    MessageDef* messages;
    int next_id;
} MessageRegistry;

MessageRegistry* create_message_registry(void);
void free_message_registry(MessageRegistry* registry);

int register_message_type(MessageRegistry* registry, const char* name, MessageFieldDef* fields);
MessageDef* lookup_message(MessageRegistry* registry, const char* name);
MessageDef* lookup_message_by_id(MessageRegistry* registry, int id);

typedef struct MessageInstance {
    int message_id;
    void** field_values;
    int field_count;
} MessageInstance;

MessageInstance* create_message_instance(MessageDef* def);
void free_message_instance(MessageInstance* msg);

#endif
