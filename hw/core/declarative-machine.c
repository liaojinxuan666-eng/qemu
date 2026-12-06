/*
 * Experimental declarative machine configured via JSON/QAPI
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/qapi-visit-machine-config.h"
#include "qapi/qobject-input-visitor.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "qobject/qobject.h"
#include "qom/qom-qobject.h"
#include "qemu/error-report.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/qdev.h"
#include "hw/core/sysbus.h"
#include "system/address-spaces.h"

#define TYPE_DECLARATIVE_MACHINE MACHINE_TYPE_NAME("x-declarative")
OBJECT_DECLARE_SIMPLE_TYPE(DeclarativeMachineState, DECLARATIVE_MACHINE)

struct DeclarativeMachineState {
    MachineState parent_obj;
    char *config_path;
};

static char *declarative_get_config(Object *obj, Error **errp)
{
    DeclarativeMachineState *dms = DECLARATIVE_MACHINE(obj);
    return g_strdup(dms->config_path);
}

static void declarative_set_config(Object *obj, const char *value, Error **errp)
{
    DeclarativeMachineState *dms = DECLARATIVE_MACHINE(obj);
    g_free(dms->config_path);
    dms->config_path = g_strdup(value);
}

static DeclarativeMachineConfig *parse_machine_config(const char *path,
                                                      Error **errp)
{
    g_autofree char *contents = NULL;
    g_autoptr(GError) gerr = NULL;
    QObject *qobj = NULL;
    Visitor *v = NULL;
    DeclarativeMachineConfig *cfg = NULL;

    if (!g_file_get_contents(path, &contents, NULL, &gerr)) {
        error_setg(errp, "Failed to read config '%s': %s", path, gerr->message);
        return NULL;
    }

    qobj = qobject_from_json(contents, errp);
    if (!qobj) {
        return NULL;
    }

    v = qobject_input_visitor_new(qobj);
    visit_type_DeclarativeMachineConfig(v, NULL, &cfg, errp);
    visit_free(v);
    qobject_unref(qobj);
    return cfg;
}

static bool apply_device_props(Object *obj, QObject *props, Error **errp)
{
    QDict *dict;
    const QDictEntry *ent;

    if (!props) {
        return true;
    }
    dict = qobject_to(QDict, props);
    if (!dict) {
        error_setg(errp, "'props' must be a JSON object");
        return false;
    }

    for (ent = qdict_first(dict); ent; ent = qdict_next(dict, ent)) {
        if (!object_property_set_qobject(obj, qdict_entry_key(ent),
                                         qdict_entry_value(ent), errp)) {
            return false;
        }
    }
    return true;
}

static void declarative_machine_init(MachineState *ms)
{
    DeclarativeMachineState *dms = DECLARATIVE_MACHINE(ms);
    MemoryRegion *sysmem = get_system_memory();
    g_autoptr(GHashTable) devs = g_hash_table_new(g_str_hash, g_str_equal);
    DeclarativeMachineConfig *cfg;
    Error *err = NULL;

    if (!dms->config_path) {
        error_report("x-declarative machine requires 'config=<path.json>'");
        exit(1);
    }

    cfg = parse_machine_config(dms->config_path, &err);
    if (!cfg) {
        error_report_err(err);
        exit(1);
    }

    /* 1. Map RAM / ROM regions */
    for (DeclarativeMemoryConfigList *ml = cfg->memory; ml; ml = ml->next) {
        DeclarativeMemoryConfig *m = ml->value;
        MemoryRegion *mr = g_new0(MemoryRegion, 1);

        if (!memory_region_init_ram(mr, OBJECT(ms), m->name, m->size, &err)) {
            error_report_err(err);
            exit(1);
        }
        if (m->has_readonly && m->readonly) {
            memory_region_set_readonly(mr, true);
        }
        memory_region_add_subregion(sysmem, m->base, mr);
    }

    /* 2. Instantiate CPUs */
    if (cfg->cpu) {
        uint32_t count = cfg->cpu->has_count ? cfg->cpu->count : 1;
        for (uint32_t i = 0; i < count; i++) {
            if (!cpu_create(cfg->cpu->type)) {
                error_report("Unable to create CPU '%s'", cfg->cpu->type);
                exit(1);
            }
        }
    }

    /* 3. Instantiate and map SysBus devices */
    for (DeclarativeDeviceConfigList *dl = cfg->devices; dl; dl = dl->next) {
        DeclarativeDeviceConfig *d = dl->value;
        DeviceState *dev;
        SysBusDevice *sbd;

        if (!object_class_by_name(d->type)) {
            error_report("Unknown device type '%s'", d->type);
            exit(1);
        }

        dev = qdev_new(d->type);
        if (!object_dynamic_cast(OBJECT(dev), TYPE_SYS_BUS_DEVICE)) {
            error_report("Device '%s' (%s) is not a SysBusDevice",
                         d->id, d->type);
            exit(1);
        }

        if (!apply_device_props(OBJECT(dev), d->props, &err)) {
            error_report_err(err);
            exit(1);
        }

        sbd = SYS_BUS_DEVICE(dev);
        if (!sysbus_realize_and_unref(sbd, &err)) {
            error_report_err(err);
            exit(1);
        }

        for (DeclarativeMmioConfigList *mml = d->mmio; mml; mml = mml->next) {
            DeclarativeMmioConfig *mm = mml->value;
            uint32_t idx = mm->has_index ? mm->index : 0;
            sysbus_mmio_map(sbd, idx, mm->addr);
        }

        g_hash_table_insert(devs, d->id, dev);
    }

    /* 4. Wire IRQs */
    for (DeclarativeIrqConfigList *il = cfg->irqs; il; il = il->next) {
        DeclarativeIrqConfig *ic = il->value;
        DeviceState *src = g_hash_table_lookup(devs, ic->src_id);
        DeviceState *dst = g_hash_table_lookup(devs, ic->dst_id);
        uint32_t src_irq = ic->has_src_irq ? ic->src_irq : 0;
        uint32_t dst_irq = ic->has_dst_irq ? ic->dst_irq : 0;
        qemu_irq pin;

        if (!src || !dst) {
            error_report("IRQ wiring references unknown device '%s' -> '%s'",
                         ic->src_id, ic->dst_id);
            exit(1);
        }

        pin = ic->dst_gpio ? qdev_get_gpio_in_named(dst, ic->dst_gpio, dst_irq)
                           : qdev_get_gpio_in(dst, dst_irq);
        sysbus_connect_irq(SYS_BUS_DEVICE(src), src_irq, pin);
    }

    qapi_free_DeclarativeMachineConfig(cfg);
}

static void declarative_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Experimental declarative machine configured via JSON";
    mc->init = declarative_machine_init;
    mc->max_cpus = 64;
    mc->default_ram_size = 0;

    object_class_property_add_str(oc, "config",
                                  declarative_get_config,
                                  declarative_set_config);
    object_class_property_set_description(oc, "config",
                                          "Path to JSON machine configuration");
}

static const TypeInfo declarative_machine_info = {
    .name = TYPE_DECLARATIVE_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(DeclarativeMachineState),
    .class_init = declarative_machine_class_init,
};

static void declarative_machine_register_types(void)
{
    type_register_static(&declarative_machine_info);
}

type_init(declarative_machine_register_types)