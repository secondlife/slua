default {
  state_entry() {
    print(1 == 1);
    print(1 == 2);
    print(1 != 2);
    print(1 < 2);
    print(1 > 2);
    print(1 >= 2);
    print(1 <= 2);
    print(2 <= 2);
    print(2 >= 2);

    // `<=` and `>=` are "not greater" and "not less", which are both true against NaN
    float nan = (float)"nan";
    print(nan >= 1.0);
    print(nan <= 1.0);
    print(1.0 >= nan);
    print(1.0 <= nan);
    print(nan < 1.0);
    print(nan > 1.0);
    print(nan == nan);
    print(nan != nan);
  }
}
