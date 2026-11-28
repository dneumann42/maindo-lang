#include "reader.hpp"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace
{
void PrintAst(std::ostream &out, const Node &node)
{
    switch (node.type)
    {
    case Node::Type::List:
        out << '(';
        for (auto child = node.children.begin(); child != node.children.end();
             ++child)
        {
            if (child != node.children.begin())
                out << ' ';
            PrintAst(out, *child);
        }
        out << ')';
        break;
    case Node::Type::String:
        out << '"';
        for (const char chr : node.lexeme)
        {
            switch (chr)
            {
            case '\n':
                out << "\\n";
                break;
            case '\r':
                out << "\\r";
                break;
            case '\t':
                out << "\\t";
                break;
            case '\\':
                out << "\\\\";
                break;
            case '"':
                out << "\\\"";
                break;
            default:
                out << chr;
                break;
            }
        }
        out << '"';
        break;
    case Node::Type::Symbol:
    case Node::Type::Number:
        out << node.lexeme;
        break;
    }
}
} // namespace

int main(int argc, char **argv)
{
    if (argc > 2)
    {
        std::cerr << "usage: maindo [file|-]\n";
        return EXIT_FAILURE;
    }

    const std::string_view path = argc == 2 ? argv[1] : "-";
    try
    {
        std::ifstream file;
        if (path != "-")
        {
            file.open(argv[1]);
            if (!file)
                throw std::runtime_error("unable to open input");
        }
        std::istream &input = path == "-" ? std::cin : file;
        const std::string source{std::istreambuf_iterator<char>(input), {}};
        PrintAst(std::cout, Read(source));
        std::cout << '\n';
    }
    catch (const std::exception &error)
    {
        std::cerr << (path == "-" ? "<stdin>" : path) << ':' << error.what()
                  << '\n';
        return EXIT_FAILURE;
    }
}
