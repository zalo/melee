#pragma once
#ifdef __cplusplus
extern "C" {
#endif
void MeleeNativePumpAlarms(void);
void MeleeNativeAlarmHoldFrame(void); /* online time-sync hold: delays the alarm clock one frame */
void MeleeNativeReportThreadInfo(void);
extern int MeleeNativeSkipSavePrompt;
void MeleeNativeConfigureOS(const char* user_path, void (*reset)(int));
#ifdef __cplusplus
}
#endif
