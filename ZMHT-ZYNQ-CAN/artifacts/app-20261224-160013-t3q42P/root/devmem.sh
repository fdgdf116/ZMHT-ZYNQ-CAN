#!/bin/sh
# Existing board register sequence, unchanged. Requires matching PL.
devmem 0xa1000080

devmem 0xa1000000 32 0
devmem 0xa1000000 32 1
devmem 0xa1000008 32 1
devmem 0xa1000008 32 0

CHN=0
#devmem $((0xa0100100 + CHN*0x1000)) 32 1
#devmem $((0xa0100104 + CHN*0x1000)) 32 2
#devmem $((0xa0100108 + CHN*0x1000)) 32 8
#devmem $((0xa010010c + CHN*0x1000)) 32 0
#devmem $((0xa0100110 + CHN*0x1000)) 32 0
#devmem $((0xa0100114 + CHN*0x1000)) 32 0
#devmem $((0xa0100118 + CHN*0x1000)) 32 1
#devmem $((0xa010011c + CHN*0x1000)) 32 1
#devmem $((0xa0100120 + CHN*0x1000)) 32 1024
#devmem $((0xa0100124 + CHN*0x1000)) 32 1024
#devmem $((0xa0100128 + CHN*0x1000)) 32 1024
#devmem $((0xa010012c + CHN*0x1000)) 32 1
#devmem $((0xa0100130 + CHN*0x1000)) 32 0
#devmem $((0xa0100134 + CHN*0x1000)) 32 0
#devmem $((0xa0100140 + CHN*0x1000)) 32 2
#devmem $((0xa0100180 + CHN*0x1000)) 32 1

#devmem $((0xa0200200 + CHN*0x1000)) 32 1
#devmem $((0xa0200208 + CHN*0x1000)) 32 8
#devmem $((0xa0200214 + CHN*0x1000)) 32 0
#devmem $((0xa0200234 + CHN*0x1000)) 32 $CHN
#devmem $((0xa020023c + CHN*0x1000)) 32 0
#devmem $((0xa0200280 + CHN*0x1000)) 32 1


#CHN=1
#devmem $((0xa0100100 + CHN*0x1000)) 32 1
#devmem $((0xa0100104 + CHN*0x1000)) 32 2
#devmem $((0xa0100108 + CHN*0x1000)) 32 8
#devmem $((0xa010010c + CHN*0x1000)) 32 0
#devmem $((0xa0100110 + CHN*0x1000)) 32 0
#devmem $((0xa0100114 + CHN*0x1000)) 32 0
#devmem $((0xa0100118 + CHN*0x1000)) 32 1
#devmem $((0xa010011c + CHN*0x1000)) 32 1
#devmem $((0xa0100120 + CHN*0x1000)) 32 1024
#devmem $((0xa0100124 + CHN*0x1000)) 32 1024
#devmem $((0xa0100128 + CHN*0x1000)) 32 1024
#devmem $((0xa010012c + CHN*0x1000)) 32 1
#devmem $((0xa0100130 + CHN*0x1000)) 32 0
#devmem $((0xa0100134 + CHN*0x1000)) 32 0
#devmem $((0xa0100140 + CHN*0x1000)) 32 2
#devmem $((0xa0100180 + CHN*0x1000)) 32 1

#devmem $((0xa0200200 + CHN*0x1000)) 32 1
#devmem $((0xa0200208 + CHN*0x1000)) 32 8
#devmem $((0xa0200214 + CHN*0x1000)) 32 0
#devmem $((0xa0200234 + CHN*0x1000)) 32 $CHN
#devmem $((0xa020023c + CHN*0x1000)) 32 0
#devmem $((0xa0200280 + CHN*0x1000)) 32 1

#CHN=2
#devmem $((0xa0100100 + CHN*0x1000)) 32 1
#devmem $((0xa0100104 + CHN*0x1000)) 32 2
#devmem $((0xa0100108 + CHN*0x1000)) 32 8
#devmem $((0xa010010c + CHN*0x1000)) 32 0
#devmem $((0xa0100110 + CHN*0x1000)) 32 0
#devmem $((0xa0100114 + CHN*0x1000)) 32 0
#devmem $((0xa0100118 + CHN*0x1000)) 32 1
#devmem $((0xa010011c + CHN*0x1000)) 32 1
#devmem $((0xa0100120 + CHN*0x1000)) 32 1024
#devmem $((0xa0100124 + CHN*0x1000)) 32 1024
#devmem $((0xa0100128 + CHN*0x1000)) 32 1024
#devmem $((0xa010012c + CHN*0x1000)) 32 1
#devmem $((0xa0100130 + CHN*0x1000)) 32 0
#devmem $((0xa0100134 + CHN*0x1000)) 32 0
#devmem $((0xa0100140 + CHN*0x1000)) 32 2
#devmem $((0xa0100180 + CHN*0x1000)) 32 1

#devmem $((0xa0200200 + CHN*0x1000)) 32 1
#devmem $((0xa0200208 + CHN*0x1000)) 32 8
#devmem $((0xa0200214 + CHN*0x1000)) 32 0
#devmem $((0xa0200234 + CHN*0x1000)) 32 $CHN
#devmem $((0xa020023c + CHN*0x1000)) 32 0
#devmem $((0xa0200280 + CHN*0x1000)) 32 1

#CHN=3
#devmem $((0xa0100100 + CHN*0x1000)) 32 1
#devmem $((0xa0100104 + CHN*0x1000)) 32 2
#devmem $((0xa0100108 + CHN*0x1000)) 32 8
#devmem $((0xa010010c + CHN*0x1000)) 32 0
#devmem $((0xa0100110 + CHN*0x1000)) 32 0
#devmem $((0xa0100114 + CHN*0x1000)) 32 0
#devmem $((0xa0100118 + CHN*0x1000)) 32 1
#devmem $((0xa010011c + CHN*0x1000)) 32 1
#devmem $((0xa0100120 + CHN*0x1000)) 32 1024
#devmem $((0xa0100124 + CHN*0x1000)) 32 1024
#devmem $((0xa0100128 + CHN*0x1000)) 32 1024
#devmem $((0xa010012c + CHN*0x1000)) 32 1
#devmem $((0xa0100130 + CHN*0x1000)) 32 0
#devmem $((0xa0100134 + CHN*0x1000)) 32 0
#devmem $((0xa0100140 + CHN*0x1000)) 32 2
#devmem $((0xa0100180 + CHN*0x1000)) 32 1

#devmem $((0xa0200200 + CHN*0x1000)) 32 1
#devmem $((0xa0200208 + CHN*0x1000)) 32 8
#devmem $((0xa0200214 + CHN*0x1000)) 32 0
#devmem $((0xa0200234 + CHN*0x1000)) 32 $CHN
#devmem $((0xa020023c + CHN*0x1000)) 32 0
#devmem $((0xa0200280 + CHN*0x1000)) 32 1

#CHN=4
#devmem $((0xa0100100 + CHN*0x1000)) 32 1
#devmem $((0xa0100104 + CHN*0x1000)) 32 2
#devmem $((0xa0100108 + CHN*0x1000)) 32 8
#devmem $((0xa010010c + CHN*0x1000)) 32 0
#devmem $((0xa0100110 + CHN*0x1000)) 32 0
#devmem $((0xa0100114 + CHN*0x1000)) 32 0
#devmem $((0xa0100118 + CHN*0x1000)) 32 1
#devmem $((0xa010011c + CHN*0x1000)) 32 1
#devmem $((0xa0100120 + CHN*0x1000)) 32 1024
#devmem $((0xa0100124 + CHN*0x1000)) 32 1024
#devmem $((0xa0100128 + CHN*0x1000)) 32 1024
#devmem $((0xa010012c + CHN*0x1000)) 32 1
#devmem $((0xa0100130 + CHN*0x1000)) 32 0
#devmem $((0xa0100134 + CHN*0x1000)) 32 0
#devmem $((0xa0100140 + CHN*0x1000)) 32 2
#devmem $((0xa0100180 + CHN*0x1000)) 32 1

#devmem $((0xa0200200 + CHN*0x1000)) 32 1
#devmem $((0xa0200208 + CHN*0x1000)) 32 8
#devmem $((0xa0200214 + CHN*0x1000)) 32 0
#devmem $((0xa0200234 + CHN*0x1000)) 32 $CHN
#devmem $((0xa020023c + CHN*0x1000)) 32 0
#devmem $((0xa0200280 + CHN*0x1000)) 32 1

#CHN=5
#devmem $((0xa0100100 + CHN*0x1000)) 32 1
#devmem $((0xa0100104 + CHN*0x1000)) 32 2
#devmem $((0xa0100108 + CHN*0x1000)) 32 8
#devmem $((0xa010010c + CHN*0x1000)) 32 0
#devmem $((0xa0100110 + CHN*0x1000)) 32 0
#devmem $((0xa0100114 + CHN*0x1000)) 32 0
#devmem $((0xa0100118 + CHN*0x1000)) 32 1
#devmem $((0xa010011c + CHN*0x1000)) 32 1
#devmem $((0xa0100120 + CHN*0x1000)) 32 1024
#devmem $((0xa0100124 + CHN*0x1000)) 32 1024
#devmem $((0xa0100128 + CHN*0x1000)) 32 1024
#devmem $((0xa010012c + CHN*0x1000)) 32 1
#devmem $((0xa0100130 + CHN*0x1000)) 32 0
#devmem $((0xa0100134 + CHN*0x1000)) 32 0
#devmem $((0xa0100140 + CHN*0x1000)) 32 2
#devmem $((0xa0100180 + CHN*0x1000)) 32 1

#devmem $((0xa0200200 + CHN*0x1000)) 32 1
#devmem $((0xa0200208 + CHN*0x1000)) 32 8
#devmem $((0xa0200214 + CHN*0x1000)) 32 0
#devmem $((0xa0200234 + CHN*0x1000)) 32 $CHN
#devmem $((0xa020023c + CHN*0x1000)) 32 0
#devmem $((0xa0200280 + CHN*0x1000)) 32 1




devmem 0xa10000ec

# Format high physical addresses as hex; avoid signed decimal parsing.
for CHN in $(seq 0 15); do
	devmem "$(printf '0xa0a%02xa00' "$CHN")" 32 0
	devmem "$(printf '0xa0a%02xa04' "$CHN")" 32 0x6d
	devmem "$(printf '0xa0a%02xa08' "$CHN")" 32 16
	devmem "$(printf '0xa0a%02xa0c' "$CHN")" 32 0x16
done

