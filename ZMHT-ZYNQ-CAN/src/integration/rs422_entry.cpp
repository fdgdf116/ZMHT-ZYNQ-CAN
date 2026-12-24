/* Bridge the 422 C++ entry to the C runtime supervisor. */
int rs422_main(int argc, char **argv);

extern "C" int rs422_run(void)
{
    char name[] = "rs422";
    char *argv[] = {name, nullptr};
    return rs422_main(1, argv);
}
