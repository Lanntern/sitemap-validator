#pragma once
#include <windows.h>
#include <commctrl.h>

namespace desktop {
inline void task_dialog(HWND owner,const wchar_t* headline,const wchar_t* message,const wchar_t* icon) {
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize=sizeof dialog;
    dialog.hwndParent=owner;
    dialog.dwFlags=TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    dialog.dwCommonButtons=TDCBF_OK_BUTTON;
    dialog.pszWindowTitle=L"Site Audit";
    dialog.pszMainInstruction=headline;
    dialog.pszContent=message;
    dialog.pszMainIcon=icon;
    TaskDialogIndirect(&dialog,nullptr,nullptr,nullptr);
}
}
