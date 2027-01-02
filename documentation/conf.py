# Sphinx configuration for the CA Gateway documentation.
#
# Build HTML:  make html      (output in build/html)
# Build PDF:   make latexpdf  (output in build/latex, needs a TeX distribution with latexmk)

import importlib.util
import pathlib
import re

project = "EPICS Channel Access Gateway v3"
author = "EPICS Collaboration"
copyright = "EPICS Collaboration; see LICENSE"


def _gateway_version() -> str:
    """The version from ../src/gateVersion.h, e.g. "3.0.0~a1"."""
    header = (pathlib.Path(__file__).parent.parent / "src" / "gateVersion.h").read_text()
    numbers = [re.search(rf"#define GATEWAY_{name}\s+(\d+)", header).group(1)
               for name in ("VERSION", "REVISION", "MODIFICATION")]
    return ".".join(numbers) + re.search(r'#define GATEWAY_SUFFIX\s+"(.*)"', header).group(1)


version = release = _gateway_version()

extensions = [
    "sphinx.ext.todo",
    "sphinx.ext.intersphinx",
    "sphinx.ext.graphviz",  # drawings (.. graph::), as in p4p's documentation; needs Graphviz's dot
]
graphviz_output_format = "svg"

exclude_patterns = ["build", "Thumbs.db", ".DS_Store"]

# Every page starts with these substitutions available.
rst_prolog = """
.. |gw| replace:: CA Gateway
.. |v2| replace:: classic Gateway
"""

primary_domain = None
highlight_language = "none"
todo_include_todos = True

# Fail the build on broken references when run with -n (see Makefile's "check" target).
nitpicky = False

intersphinx_mapping = {}

# --- HTML ---------------------------------------------------------------------------------
# Furo (pip install -r requirements.txt); falls back to Sphinx's built-in default theme,
# so a bare Sphinx installation still builds the site.
if importlib.util.find_spec("furo"):
    html_theme = "furo"
    html_theme_options = {
        "navigation_with_keys": True,
    }
    pygments_style = "sphinx"
    pygments_dark_style = "monokai"
else:
    html_theme = "alabaster"
    html_theme_options = {"fixed_sidebar": True, "page_width": "1100px"}
html_title = f"CA Gateway {version}"
html_show_sourcelink = False
html_logo = "_static/ca-gateway-icon.svg"
html_favicon = "_static/ca-gateway-icon.svg"
html_static_path = ["_static"]
html_css_files = ["custom.css"]

# --- LaTeX / PDF --------------------------------------------------------------------------
latex_engine = "pdflatex"
latex_documents = [
    ("index", "ca-gateway.tex", "EPICS Channel Access Gateway v3", author, "manual"),
]
latex_elements = {
    "papersize": "a4paper",
    "pointsize": "10pt",
    # Long command lines and JSON samples: allow breaks in verbatim text.
    "sphinxsetup": "verbatimwrapslines=true, verbatimforcewraps=true",
}
latex_show_urls = "footnote"
latex_show_pagerefs = True
