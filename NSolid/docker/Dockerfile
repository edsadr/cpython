# CPython 3.12 with N|Solid's agent for Python, for the N|Solid Console's
# end-to-end suite (its E2E_PYTHON_AGENT_IMAGE): the suite runs `python` in
# it with NSOLID_GRPC set, and the agent starts by itself.
#
# .github/workflows/nsolid-wheels.yml builds it from the manylinux wheels it
# made, as the context:
#
#   docker build -f NSolid/docker/Dockerfile -t nsolid-python wheelhouse/
FROM python:3.12-slim
COPY *.whl /wheels/
RUN pip install --no-cache-dir --no-index --find-links /wheels nsolid \
  && rm -rf /wheels \
  && python -c "import _nsolid, nsolid"
