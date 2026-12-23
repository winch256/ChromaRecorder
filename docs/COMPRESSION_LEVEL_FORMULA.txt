preset:     SPEED = 0, BALANCE = 1, QUALITY = 2, HIGH_QUALITY = 3
preencode:  0 = off, 1 = on
vbaq:       0 = off, 1 = on

if preset == SPEED and preencode == 0 and vbaq == 0:
    value = 0
elif preset == BALANCE and preencode == 1 and vbaq == 1:
    value = 1                      # equivalent to 27
else:
    value = 1 + 2*preset + 8*preencode + 16*vbaq
    
'''
0        = SPEED,  no preencode, no VBAQ
1 == 27  = BALANCE, preencode, VBAQ
32       = reserved bit only -> behaves like 0
>32      = clamped to 32 by FFmpeg -> behaves like 0
<0       = unset/default -> behaves like 0 here
'''
