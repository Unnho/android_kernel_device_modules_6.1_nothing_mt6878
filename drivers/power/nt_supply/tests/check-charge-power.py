#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise production power budgets, PPS selection and PD transition ordering."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
power = (root / "mtk_charge_power.c").read_text()
power = power[power.index("u32 mtk_charge_power_limit_mw("):power.index("static ssize_t charge_power_limit_show(")]
pd = (root / "mtk_pd_hal.c").read_text()
methods = pd[pd.index("int pd_hal_set_input_current("):pd.index("int pd_hal_vbat_mon_en(")] + pd[pd.index("int pd_hal_set_adapter_cap("):pd.index("int pd_hal_is_charger_enable(")]
pe5 = (root / "mtk_pe5.c").read_text()
pps_methods = pe5[pe5.index("static u32 pe50_get_ita_pwr_lmt_by_vta("):pe5.index("static inline u32 pe50_get_ita_tracking_max(")]
pps_methods += pe5[pe5.index("static bool pe50_charge_power_supported("):pe5.index("static int pe50_is_algo_ready(")]
basic = (root / "mtk_basic_charger.c").read_text()
pps_methods += basic[basic.index("static bool charge_power_allows_algorithm("):basic.index("static bool support_fast_charging(")]
fixture = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
typedef uint32_t u32;
typedef uint64_t u64;
#define READ_ONCE(v) (v)
#define EXPORT_SYMBOL_GPL(n)
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define div_u64(n,d) ((n)/(d))
#define pd_dbg(...) ((void)0)
enum chg_idx { CHG1, CHG2 };
#define MTK_PD 0
static u32 power_limit_mw;
/* POWER_METHODS */
struct charger_device { u32 input; int read_error, write_error, writes; };
struct pd_hal { struct charger_device *chg1_dev, *chg2_dev; void *adapter; };
struct mtk_pd { int power_voltage_mv; };
struct device { struct mtk_pd *data; };
struct chg_alg_device { struct device dev; struct pd_hal *hal; unsigned alg_id; };
#define PDC_ID (1 << 2)
#define PE5_ID (1 << 4)
#define PE50_VTA_INIT 5000
#define PE50_ITA_INIT 3000
#define PE50_INFO(...) ((void)0)
#define precise_div(n,d) (((n)+(d)/2)/(d))
struct pe50_ta_auth_data { bool pwr_lmt, support_cc; u32 pdp, ita_step; };
struct pe50_algo_data { u32 ita_lmt; struct pe50_ta_auth_data ta_auth_data; };
struct pe50_algo_info { struct pe50_algo_data *data; };
/* PPS_METHODS */
static int vbus_mv, adc_reads, cap_calls, cap_error;
static void *dev_get_drvdata(struct device *d) { return d->data; }
static void *chg_alg_dev_get_drv_hal_data(struct chg_alg_device *a) { return a->hal; }
static int pd_hal_get_vbus(struct chg_alg_device *a) { (void)a; adc_reads++; return vbus_mv*1000; }
static int charger_dev_get_input_current(struct charger_device *d, u32 *out) { *out=d->input; return d->read_error; }
static int charger_dev_set_input_current(struct charger_device *d, u32 value) {
 d->writes++; if(d->write_error)return d->write_error; d->input=value; return 0;
}
static int adapter_dev_set_cap(void *adapter, int mode, int mv, int ma) {
 struct charger_device *d=adapter; (void)mode; (void)ma;
 cap_calls++;
 if(power_limit_mw) assert(d->input<=mtk_charge_power_clamp_current(UINT32_MAX, max(mv,vbus_mv)));
 if(!cap_error)vbus_mv=mv;
 return cap_error;
}
/* PD_METHODS */
int main(void) {
 unsigned checks=0;
 power_limit_mw=0;
 assert(mtk_charge_power_clamp_current(3000000,0)==3000000);
 for(unsigned w=5;w<=33;w++)for(int mv=4000;mv<=21000;mv+=25) {
  power_limit_mw=w*1000;
  u32 ua=mtk_charge_power_clamp_current(9000000,mv);
  assert(ua%25000==0 && (u64)ua*mv<=(u64)power_limit_mw*1000000); checks++;
  assert(mtk_charge_power_clamp_current(100000,mv)==100000);
 }
 assert(mtk_charge_power_clamp_current(9000000,0)==mtk_charge_power_clamp_current(9000000,12000));
 struct charger_device chip={.input=3000000}, second={0};
 struct mtk_pd data={.power_voltage_mv=5000};
 struct pd_hal hal={.chg1_dev=&chip,.chg2_dev=&second,.adapter=&chip};
 struct chg_alg_device alg={.dev={.data=&data},.hal=&hal};
 power_limit_mw=5000; vbus_mv=5000;
 assert(pd_hal_set_adapter_cap(&alg,9000,3000)==0);
 assert(cap_calls==1 && data.power_voltage_mv==9000 && chip.input<=525000);
 assert(pd_hal_set_input_current(&alg,CHG1,3000000)==0 && chip.input<=525000);
 vbus_mv=5000; /* Even a stale ADC must respect the just-negotiated profile. */
 assert(pd_hal_set_input_current(&alg,CHG1,3000000)==0 && chip.input<=525000);
 chip.input=3000000;chip.write_error=-EIO;int before=cap_calls;
 assert(pd_hal_set_adapter_cap(&alg,9000,3000)==-EIO && cap_calls==before);
 chip.write_error=0;chip.read_error=-EIO;
 assert(pd_hal_set_adapter_cap(&alg,9000,3000)==-EIO && cap_calls==before);
 chip.read_error=0;cap_error=-EIO;data.power_voltage_mv=9000;
 assert(pd_hal_set_adapter_cap(&alg,5000,3000)==-EIO && data.power_voltage_mv==9000);
 power_limit_mw=0;adc_reads=0;
 assert(pd_hal_set_input_current(&alg,CHG1,3000000)==0 && chip.input==3000000 && adc_reads==0);
 assert(pd_hal_set_input_current(NULL,CHG1,3000000)==-EINVAL);
 struct pe50_algo_data pps_data={.ita_lmt=3000,
  .ta_auth_data={.ita_step=50,.support_cc=true}};
 struct pe50_algo_info pps={.data=&pps_data};
 for(unsigned w=5;w<=33;w++) {
  power_limit_mw=w*1000;
  assert(pe50_charge_power_supported()==(w>=16));
  for(u32 mv=5000;mv<=12000;mv+=25) {
   u32 ma=pe50_get_ita_pwr_lmt_by_vta(&pps,mv);
   assert(ma<=pps_data.ita_lmt && ma%50==0);
   assert((u64)ma*mv<=(u64)power_limit_mw*1000); checks++;
  }
  alg.alg_id=PDC_ID; assert(charge_power_allows_algorithm(&alg));
  alg.alg_id=PE5_ID; assert(charge_power_allows_algorithm(&alg));
  alg.alg_id=1; assert(!charge_power_allows_algorithm(&alg));
 }
 power_limit_mw=33000;
 assert(pe50_get_ita_pwr_lmt_by_vta(&pps,9000)==3000);
 power_limit_mw=25000;
 assert(pe50_get_ita_pwr_lmt_by_vta(&pps,9000)==2600);
 assert(pe50_get_ita_pwr_lmt_by_vta(&pps,11000)==2150);
 power_limit_mw=33000;pps_data.ta_auth_data.pwr_lmt=true;
 pps_data.ta_auth_data.pdp=18;
 assert(pe50_get_ita_pwr_lmt_by_vta(&pps,9000)==2000);
 pps_data.ita_lmt=1200;
 assert(pe50_get_ita_pwr_lmt_by_vta(&pps,9000)==1200);
 power_limit_mw=0;
 assert(pe50_charge_power_supported() && charge_power_allows_algorithm(&alg));
 assert(pe50_get_ita_pwr_lmt_by_vta(&pps,9000)==1200);
 pps_data.ita_lmt=3000;
 assert(pe50_get_ita_pwr_lmt_by_vta(&pps,9000)==2000);
 printf("PASS: %u power-budget combinations, PPS fallback/restore and PD failures\n",checks);
}
"""
with tempfile.TemporaryDirectory(prefix="tetris-charge-power-") as temp:
    work=Path(temp)
    (work/"test.c").write_text(fixture.replace("/* POWER_METHODS */",power).replace("/* PD_METHODS */",methods).replace("/* PPS_METHODS */",pps_methods))
    subprocess.run([os.environ.get("CC","cc"),"-std=c11","-Wall","-Wextra","-Werror",str(work/"test.c"),"-o",str(work/"test")],check=True)
    subprocess.run([str(work/"test")],check=True)
