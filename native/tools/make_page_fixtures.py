"""Regenerate tiny synthetic CPU graphs with ONNX's generated protobuf classes."""

from pathlib import Path

from onnx import onnx_ml_pb2 as pb

FLOAT, INT = pb.TensorProto.FLOAT, pb.TensorProto.INT64
root = Path(__file__).resolve().parents[1] / "tests" / "fixtures" / "page-models"
root.mkdir(exist_ok=True)


def model():
    return pb.GraphProto()


def tensor(items, name, shape, kind=FLOAT):
    t = items.add(name=name).type.tensor_type
    t.elem_type = kind
    for i in shape:
        if isinstance(i, int):
            t.shape.dim.add(dim_value=i)
        else:
            t.shape.dim.add(dim_param=i)


def init(g, name, shape, data, kind=FLOAT):
    t = g.initializer.add(name=name, data_type=kind, dims=shape)
    (t.float_data if kind == FLOAT else t.int64_data).extend(data)


def node(g, op, args, dest, **attrs):
    n = g.node.add(op_type=op, input=args.split(), output=[dest])
    for key, value in attrs.items():
        if isinstance(value, int):
            n.attribute.add(name=key, type=pb.AttributeProto.INT, i=value)
        else:
            n.attribute.add(name=key, type=pb.AttributeProto.INTS, ints=value)


def save(g, name):
    g.name = name
    proto = pb.ModelProto(ir_version=7, graph=g)
    proto.opset_import.add(version=11)
    (root / f"{name}.onnx").write_bytes(proto.SerializeToString(deterministic=True))


# The layout box follows the requested image size. Its score tracks brightness.
g = model()
tensor(g.input, "image", [1, 3, 640, 640])
tensor(g.input, "size", [1, 2], INT)
init(g, "labels", [1, 1], [0], INT)
init(g, "origin", [1, 2], [0, 120])
node(g, "Cast", "size", "corner", to=FLOAT)
node(g, "Concat", "origin corner", "box", axis=1)
node(g, "Unsqueeze", "box", "boxes", axes=[1])
node(g, "ReduceMean", "image", "mean", axes=[1, 2, 3], keepdims=0)
node(g, "Unsqueeze", "mean", "scores", axes=[1])
tensor(g.output, "labels", [1, 1], INT)
tensor(g.output, "boxes", [1, 1, 4])
tensor(g.output, "scores", [1, 1])
save(g, "layout")
external = g.initializer.add(name="outside", data_type=FLOAT, dims=[1], data_location=1)
external.external_data.add(key="location", value="outside.bin")
save(g, "external")

# A single table cell. The decoder follows the last token until the end token.
g = model()
tensor(g.input, "image", [1, 3, 8, 8])
node(g, "ReduceMean", "image", "features", axes=[1, 2, 3], keepdims=0)
node(g, "Identity", "features", "memory")
tensor(g.output, "features", [1])
tensor(g.output, "memory", [1])
save(g, "encoder")

g = model()
tensor(g.input, "memory", [1])
tensor(g.input, "tokens", [1, "sequence"], INT)
init(g, "last", [], [-1], INT)
init(g, "transitions", [4, 4], [float(j == i + 1) for i in range(4) for j in range(4)])
node(g, "Gather", "tokens last", "current", axis=1)
node(g, "Gather", "transitions current", "scores")
node(g, "Unsqueeze", "memory", "marks", axes=[1])
tensor(g.output, "scores", [1, 4])
tensor(g.output, "marks", [1, 1])
save(g, "decoder")

g = model()
tensor(g.input, "features", [1])
tensor(g.input, "marks", [1, 1])
init(g, "boxes", [1, 4], [0.5, 0.5, 1, 1])
tensor(g.output, "boxes", [1, 4])
save(g, "boxes")

# Dark marks on the test page drive detection. The test alphabet is A, B.
g = model()
tensor(g.input, "image", [1, 3, "height", "width"])
node(g, "ReduceMean", "image", "gray", axes=[1])
node(g, "Neg", "gray", "dark")
node(g, "Relu", "dark", "mask")
tensor(g.output, "mask", [1, 1, "height", "width"])
save(g, "detect")

g = model()
tensor(g.input, "image", [1, 3, 48, 192])
init(g, "turn", [1, 2], [1, 0])
tensor(g.output, "turn", [1, 2])
save(g, "turn")

g = model()
tensor(g.input, "image", [1, 3, 48, "width"])
init(g, "letters", [1, 2, 4], [0, 1, 0, 0, 0, 0, 1, 0])
tensor(g.output, "letters", [1, 2, 4])
save(g, "read")

# Dynamic pair classification. Only unmasked passage tokens contribute.
g = model()
for source in ("ids", "mask", "segment"):
    tensor(g.input, source, ["batch", "length"], INT)
node(g, "Mul", "ids mask", "included")
node(g, "Mul", "included segment", "passage")
node(g, "Cast", "passage", "values", to=FLOAT)
node(g, "ReduceSum", "values", "logits", axes=[1])
tensor(g.output, "logits", ["batch", 1])
save(g, "rank")
