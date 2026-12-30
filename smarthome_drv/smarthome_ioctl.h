#ifndef SMARTHOME_IOCTL_H
#define SMARTHOME_IOCTL_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <sys/ioctl.h>
#include <stdint.h>
#endif

#define SMARTHOME_IOC_MAGIC 'S'

/* LED 模式：每顆 LED 佔 2 bits，或用 solid_mask / blink_mask 表示 (bit 0..3) */
struct smarthome_led_cfg {
    uint32_t solid_mask;   /* bit i = 1 -> LED(i+1) 恆亮 */
    uint32_t blink_mask;   /* bit i = 1 -> LED(i+1) 閃爍 (優先於 solid) */
};

/* 保險室解鎖與黑盒子紀錄請求 */
struct smarthome_unlock_req {
    char password[16];     /* 使用者於中控台輸入之密碼 */
    int32_t remote_auth;   /* 1 = 手機網頁已按下 Authorize */
    int32_t ai_verified;   /* 1 = AI 確認合法識別色且無異常闖入 */
    int32_t result;        /* 回傳：1 = 解鎖成功, 0 = 失敗 */
    char reason[48];       /* 結果摘要 (寫入黑盒子) */
};

/* 一般事件寫入黑盒子 (如模式切換、異常警報) */
struct smarthome_log_req {
    char action[24];
    char detail[48];
};

#define SMARTHOME_IOC_SET_LEDS    _IOW(SMARTHOME_IOC_MAGIC, 1, struct smarthome_led_cfg)
#define SMARTHOME_IOC_READ_ADC    _IOR(SMARTHOME_IOC_MAGIC, 2, int32_t)
#define SMARTHOME_IOC_UNLOCK      _IOWR(SMARTHOME_IOC_MAGIC, 3, struct smarthome_unlock_req)
#define SMARTHOME_IOC_LOG_EVENT   _IOW(SMARTHOME_IOC_MAGIC, 4, struct smarthome_log_req)
#define SMARTHOME_IOC_CLEAR_LOG   _IO(SMARTHOME_IOC_MAGIC, 5)

#endif /* SMARTHOME_IOCTL_H */
