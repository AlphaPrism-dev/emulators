exec(open('acc.py').read().split('for p in')[0])
names={0xf06:'media_mount_state_slot1',0xf07:'media_mount_state_slot2',0x177b:'media_movie_recordable_state_slot1',0x177c:'media_movie_recordable_state_slot2',0xf3b:'media_filesystem_mount_state_slot1',0xf16:'media_supported_state_slot1',0x80b:'setting_rec_media_during_hdmi_output',0x5a3:'setting_movie_recording_media',0x5a4:'setting_relay_rec',0xc8:'lens_information',0x5f3:'setting_release_wo_lens',0x2f4:'focus_init_error',0x2f5:'zoom_init_error',0x1bf:'date_time_set_status',0x2ef:'cwb_one_push_processing',0x1c1:'temperature_state_box',0xcf:'lens_retracted_status',0xfe6:'movie_recording_state'}
for p,n in names.items():
    b=0x5340870+48*p; s1=q(b+8); g3=q(b+24)
    print(f"{p:#x} {n}: set {s1:#x} [{d[s1:s1+4].hex()}] getter {g3:#x} [{d[g3:g3+4].hex()}] ret@{g3+8:#x} storage vaddr {dec(s1)[1]:#x}")
