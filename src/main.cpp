#include <iostream>
#include <memory>

int main(int argc, char **argv)
{
    const std::string_view SRC = R"maindo(

        (print (+ 1 2 3))

      )maindo";

    return EXIT_SUCCESS;
}
