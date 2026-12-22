#ifndef LATC_PLAN_CFG_H
#define LATC_PLAN_CFG_H

#include "cfg_program.h"
#include "lat-translation-config.h"

#define LATC_PLAN_CFG_NAME "base.cfg"
#define LATC_PLAN_CFG_JUMP_TABLES (1u << 0)

typedef struct LatcPlanCfgIdentity {
    uint8_t source[32];
    uint8_t input_tbset[32];
    uint8_t translation_config[32];
    uint32_t analysis_options;
} LatcPlanCfgIdentity;

typedef struct LatcPlanCfgInfo {
    uint8_t header_sha[32];
    uint8_t payload_sha[32];
    uint64_t bytes;
} LatcPlanCfgInfo;

int latc_read_translation_config(const char *path, LatTranslationConfig *config,
                                 char *error, size_t error_size);
int latc_plan_cfg_config_digest(const char *path, uint8_t digest[32],
                                char *error, size_t error_size);
int latc_plan_cfg_write(const char *path, const LatcPlanCfgIdentity *identity,
                         const CfgProgram *program, LatcPlanCfgInfo *info,
                         char *error, size_t error_size);
int latc_plan_cfg_read(const char *path, const LatcPlanCfgIdentity *identity,
                        const LatcPlanCfgInfo *expected, CfgProgram *program,
                        char *error, size_t error_size);

#endif
