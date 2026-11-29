function Link(link)
    local pages = { ["tutorial.md"] = "tutorial.html", ["eval.md"] = "eval.html" }
    link.target = pages[link.target] or link.target
    return link
end
