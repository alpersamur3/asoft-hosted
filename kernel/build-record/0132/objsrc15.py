#!/usr/bin/env python3 -I
# objsrc15.py OBJROOT OBJ... : the source file (relative to xnu-work) each object is compiled from, by its compile record
import json, sys, glob, os
O = sys.argv[1]
by = {}
for j in glob.glob(O + '/*/DEVELOPMENT/*.json'):
    r = json.loads(open(j).read().strip().rstrip(','))
    obj = os.path.relpath(os.path.join(r['directory'], r['output']), O)
    by[obj] = r['file']
for o in sys.argv[2:]:
    print(o, by.get(o, 'NONE'))
