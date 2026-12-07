default {
  state_entry() {
    print(0x4 >> 1);
    print(0xFAaaAAaa >> 4);
    print(0xF << 4);
    print(3 & 2);
    print(1 | 2);
    print(3 ^ 5);
    print(~0xFFffFFf0);
    // Only the low 5 bits of the shift count matter
    integer count = 32;
    print(1 << count);
    print(1 << -1);
    print(8 >> 33);
    integer negative = -8;
    print(negative >> 33);
    print(negative >> -1);
  }
}
