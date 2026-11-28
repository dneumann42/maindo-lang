#include <exception>
#include <iostream>

extern "C" void *maindo_entry(void *);
extern "C" void md_run(void *(*)(void *), std::ostream *, void *);

int main()
{
    try
    {
        md_run(maindo_entry, nullptr, nullptr);
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "maindo: " << error.what() << '\n';
        return 1;
    }
}
