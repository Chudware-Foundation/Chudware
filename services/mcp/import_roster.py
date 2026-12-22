"""Import body identities shared by picked context and describe_part."""

from collections.abc import Mapping


def import_body_roster(fid: str, params: Mapping) -> list[dict]:
    """Project source labels onto surviving refs in document_solids.cpp order.

    Filters select one-based source positions or every exact match of a name.
    A missing or inconsistent roster cannot safely identify any picked body.
    """
    if not isinstance(params, Mapping):
        return []
    names = params.get("embedded_body_names")
    if not isinstance(names, list) or not names or not all(isinstance(n, str) for n in names):
        return []
    count = params.get("embedded_bodies", len(names))
    if type(count) is not int or count != len(names):
        return []
    known = set(names)
    keep, drop = params.get("keep_bodies"), params.get("exclude_bodies")
    for entries in (keep, drop):
        if entries is not None and (not isinstance(entries, list) or any(
            not (type(e) is int and 1 <= e <= count or isinstance(e, str) and e in known)
            for e in entries
        )):
            return []
    include = None if keep is None else set(keep)
    exclude = set(drop or ())
    bodies = []
    for src, name in enumerate(names, 1):
        if include is not None and src not in include and name not in include:
            continue
        if src in exclude or name in exclude:
            continue
        i = len(bodies)
        bodies.append({"ordinal": i + 1, "name": name, "ref": fid if i == 0 else f"{fid}#{i}",
                       **({"source_ordinal": src} if src != i + 1 else {})})
    return bodies
