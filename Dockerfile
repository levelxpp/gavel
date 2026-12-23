# Gavel in a container (the way to run it on macOS / Windows).
#
#   docker build -t gavel .
#   docker run --rm -p 8080:8080 --privileged gavel
#
# Why --privileged: the sandbox creates its own namespaces, mounts and seccomp filters inside the
# container, which Docker's default seccomp/AppArmor profiles forbid. The judged code is still
# isolated by Gavel's own sandbox; the flag only lets Gavel build that sandbox.
FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ cmake make python3 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN python3 scripts/make_sample_problems.py \
 && cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
 && cmake --build build -j

FROM ubuntu:24.04
# g++ and python3 are the languages the judge offers to submissions.
RUN apt-get update && apt-get install -y --no-install-recommends g++ python3 && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/build/gavel-server /src/build/gavel-judge /src/build/gavel-run /usr/local/bin/
COPY --from=build /src/problems /srv/gavel/problems
EXPOSE 8080
CMD ["gavel-server", "--host", "0.0.0.0", "--port", "8080", "--problems", "/srv/gavel/problems"]
