#!/usr/bin/env python3
"""Writes src/graph_instructions.inc and src/graph_schemas.inc from the Python core, which is only read.

Usage: generate-graph-texts.py CORE OUT_DIR
"""
import ast, json, sys
sys.dont_write_bytecode = True
core, out = sys.argv[1:]
sys.path.insert(0, core + "/src")
from ghimera import model_client as mc
from ghimera.semantic_types import *
from ghimera.identity_automation_types import *
def raw(s):
    assert ')ghn"' not in s
    parts = [s[i:i+12000] for i in range(0, len(s), 12000)]
    return "\n    ".join('R"ghn(' + p + ')ghn"' for p in parts)
L = ["// The shape an AI model is asked to answer in, for each graph job: the Python core's own schemas, unchanged.",
     "const std::map<std::string, const char*> kSchemas = {"]
for o in (SemanticProposal, SemanticReview, FactorizedSemanticReview, GroundedSemanticReview, IndependentSemanticReview,
          NativeQuotedSemanticReview, IdentityProposal, IdentityReview):
    L.append('{"%s",\n    %s},' % (o.__name__, raw(json.dumps(mc.model_schema(o), ensure_ascii=False))))
L.append("};")
open(out + "/graph_schemas.inc", "w").write("\n".join(L) + "\n")

src = open(mc.__file__).read()
tree = ast.parse(src)
inline = [n.value for n in ast.walk(tree) if isinstance(n, ast.Constant) and isinstance(n.value, str)]
def find(start):
    hit = [s for s in dict.fromkeys(inline) if s.startswith(start)]
    assert len(hit) == 1, (start, len(hit))
    return hit[0]
def lit(s):
    # adjacent literals, 110 characters a line, words kept whole
    words = s.replace("\\", "\\\\").replace('"', '\\"').split(" ")
    lines, cur = [], ""
    for i, w in enumerate(words):
        piece = w + (" " if i + 1 < len(words) else "")
        if len(cur) + len(piece) > 130: lines.append(cur); cur = ""
        cur += piece
    lines.append(cur)
    return "\n".join('    "' + l + '"' for l in lines)
T = [
 ("kEvery", find("Return exactly one JSON object matching")),
 ("kIdentityPropose", mc.INSTRUCTIONS["identity_propose"]),
 ("kIdentityReview", mc.INSTRUCTIONS["identity_review"]),
 ("kReview", mc.INSTRUCTIONS["semantic_review"]),
 ("kExtract", mc.INSTRUCTIONS["semantic_extract"]),
 ("kReviewPart", find("Independently review exactly the supplied semantic_review_selection")),
 ("kMentionKeys", mc.MENTION_KEY_INSTRUCTIONS),
 ("kNativeSpans", mc.NATIVE_SPAN_INSTRUCTIONS),
 ("kDefinitions", find(" Apply the configured role_definitions")),
 ("kContract", find(" The semantic_graph_contract is")),
 ("kReviewed", find(" This explicit reviewed profile")),
 ("kFactorized", mc.FACTORIZED_REVIEW_INSTRUCTIONS),
 ("kGrounded", mc.GROUNDED_REVIEW_INSTRUCTIONS),
 ("kAssignedRole", mc.ASSIGNED_ROLE_REVIEW_INSTRUCTIONS),
 ("kProposalDates", mc.PROPOSAL_DATE_REVIEW_INSTRUCTIONS),
 ("kIndependent", mc.INDEPENDENT_REVIEW_INSTRUCTIONS),
 ("kNativeQuote", mc.NATIVE_QUOTE_REVIEW_INSTRUCTIONS[len(mc.INDEPENDENT_REVIEW_INSTRUCTIONS):]),
 ("kItemsOnly", find(" This is an item-selection call")),
 ("kTemplateIds", find(" For assessment and answer citations") + "The client restores native spans."),
 ("kPlanGraph", find(" The planning graph contains source-local")),
 ("kPlanIdentity", find(" Identity groups are unresolved")),
 ("kPlanGaps", find(" Supplied gaps are independent")),
 ("kPlanResolved", find(" Supplied resolved identities")),
 ("kPlanRefusals", find(" Supplied semantic_refusal gaps")),
]
R = ["// The instructions of the graph jobs, word for word those of the Python core (ghimera.model_client)."]
for n, s in T: R.append("constexpr const char* %s =\n%s;" % (n, lit(s)))
open(out + "/graph_instructions.inc", "w").write("\n".join(R) + "\n")
