"""Every name cached as a property id must actually be a registered property.

An unregistered name resolves to kCustomPropertyId, and reading a style by
that id returns nothing -- while reading it by NAME finds it among the custom
properties. So caching the id of a shorthand the registry does not know
silently changes what the engine reads. `list-style` did exactly that: it
suppressed nothing, un-hid every marker, and moved four samples' box counts.

WEVA_PROP is not checked: it keeps the name beside the id and reads an
unregistered property by it.
"""
import io, os, re, sys

CORE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "libweva")
inc = io.open(os.path.join(CORE, "src", "generated", "css_properties.inc"), encoding="utf-8").read()
registered = set(re.findall(r'\{"([^"]+)", (?:true|false),', inc))

bad, seen = [], 0
for top in ("src", "include"):
    for folder, _, files in sorted(os.walk(os.path.join(CORE, top))):
        for f in sorted(files):
            if not f.endswith((".cpp", ".h", ".inc")):
                continue
            s = io.open(os.path.join(folder, f), encoding="utf-8").read()
            for name in re.findall(r'id_of\("([^"]+)"\)', s):
                seen += 1
                if name not in registered:
                    bad.append((f, name))

for f, name in bad:
    print("  %s caches an id for '%s', which is not a registered property" % (f, name))
print("%d of %d cached id(s) name something the registry does not know" % (len(bad), seen))
sys.exit(1 if bad or not seen or not registered else 0)
