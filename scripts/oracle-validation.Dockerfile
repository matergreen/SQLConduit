FROM gvenzl/oracle-free:23-full@sha256:7e95311077d8d4a2d839883f7eb8717c0a7f04fe3d4b1cd330dde8b39aa588ab
USER root
RUN microdnf install -y gcc-c++ cmake make python3 && microdnf clean all
RUN microdnf install -y gcc-toolset-13-gcc-c++ python39 && microdnf clean all
ENV PATH=/opt/rh/gcc-toolset-13/root/usr/bin:$PATH
ENV CC=gcc CXX=g++
ENTRYPOINT ["bash", "/source/scripts/validate_oracle_container.sh"]
