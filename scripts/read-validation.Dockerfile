FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates cmake g++ make python3 default-libmysqlclient-dev libpqxx-dev libpq-dev \
    unixodbc-dev tdsodbc freetds-bin && rm -rf /var/lib/apt/lists/*
WORKDIR /source
ENTRYPOINT ["bash", "/source/scripts/validate_read_container.sh"]
