# Third-Party Notices

## MariaDB Connector/C

This project vendors the upstream MariaDB Connector/C v3.4.8 GitHub source
archive. Its v3.4.8 annotated tag object is
`c356f1ca148b864c5ae48ead0eb6db4457d413ae`, which tags source commit
`46880b003653a000e9588bd73c8b1dd65088c686`.

The source archive (`mariadb-connector-c-3.4.8.tar.gz`) and its SHA-256
checksum file are stored in this repository's root, alongside this provenance.

The build applies one local modification to the extracted sources,
`patches/mariadb-connector-c-transaction-payload-event.patch`: the
replication parser returns MySQL's TRANSACTION_PAYLOAD_EVENT (type 40)
undecoded, header only, instead of failing on it.

MariaDB Connector/C is licensed under LGPL-2.1-or-later; its license text is
included as `COPYING.LIB` inside the vendored archive. The reader statically
links `libmariadbclient.a`, including the `caching_sha2_password` client
authentication plugin.
