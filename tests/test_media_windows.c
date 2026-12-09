#define main aqua_main
#include "../aqua.c"
#undef main

static __x_ABI_CWindows_CMedia_CSystemMediaTransportControlsButton test_button_value;

static HRESULT STDMETHODCALLTYPE test_button(MediaButtonArgs *args,
    __x_ABI_CWindows_CMedia_CSystemMediaTransportControlsButton *button) {
    (void)args;
    *button = test_button_value;
    return S_OK;
}

int main(int argc, char **argv) {
    __x_ABI_CWindows_CMedia_CMediaPlaybackStatus status;
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsButtonPressedEventArgsVtbl args_vtable = {0};
    MediaButtonArgs args = { &args_vtable };
    MSG message;
    media_keys_init();
    if (!media_controls || !media_registered) return 1;
    media_keys_poll();
    if (FAILED(media_controls->lpVtbl->get_PlaybackStatus(media_controls, &status)) ||
        status != MediaPlaybackStatus_Stopped) return 2;
    if (argc > 1 && strcmp(argv[1], "--hold") == 0) {
        __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsDisplayUpdater *updater = NULL;
        __x_ABI_CWindows_CMedia_CIMusicDisplayProperties *properties = NULL;
        const WCHAR title[] = L"Aqua automated media test";
        HSTRING value = NULL;
        if (FAILED(media_controls->lpVtbl->get_DisplayUpdater(media_controls, &updater)) || !updater) return 4;
        updater->lpVtbl->put_Type(updater, MediaPlaybackType_Music);
        if (FAILED(updater->lpVtbl->get_MusicProperties(updater, &properties)) || !properties) return 5;
        if (FAILED(WindowsCreateString(title, (UINT32)wcslen(title), &value))) return 6;
        properties->lpVtbl->put_Title(properties, value);
        WindowsDeleteString(value);
        properties->lpVtbl->Release(properties);
        updater->lpVtbl->Update(updater);
        updater->lpVtbl->Release(updater);
        media_controls->lpVtbl->put_PlaybackStatus(media_controls, MediaPlaybackStatus_Paused);
        for (int count = 0; count < 200; count++) {
            if (PeekMessageW(&message, NULL, WM_AQUA_MEDIA, WM_AQUA_MEDIA, PM_REMOVE)) {
                int result = message.wParam == MEDIA_NEXT ? 0 : 7;
                media_keys_release();
                return result;
            }
            Sleep(100);
        }
        media_keys_release();
        return 8;
    }
    args_vtable.get_Button = test_button;
    const struct {
        __x_ABI_CWindows_CMedia_CSystemMediaTransportControlsButton button;
        WPARAM action;
    } cases[] = {
        { SystemMediaTransportControlsButton_Play, MEDIA_PLAY },
        { SystemMediaTransportControlsButton_Pause, MEDIA_PAUSE },
        { SystemMediaTransportControlsButton_Next, MEDIA_NEXT },
        { SystemMediaTransportControlsButton_Previous, MEDIA_PREVIOUS },
    };
    for (size_t index = 0; index < sizeof cases / sizeof cases[0]; index++) {
        test_button_value = cases[index].button;
        media_invoke(&media_handler, media_controls, &args);
        if (!PeekMessageW(&message, NULL, WM_AQUA_MEDIA, WM_AQUA_MEDIA, PM_REMOVE) ||
            message.wParam != cases[index].action) return 3;
    }
    media_keys_release();
    return 0;
}
