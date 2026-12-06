/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MTK_CHARGE_POWER_H
#define __MTK_CHARGE_POWER_H

#include <linux/types.h>

struct mtk_charger;
int mtk_charge_power_init(struct mtk_charger *info);
u32 mtk_charge_power_limit_mw(void);
u32 mtk_charge_power_clamp_current(u32 current_ua, int voltage_mv);

#endif
