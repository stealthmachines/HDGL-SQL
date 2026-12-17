<?php
$path = $argv[1];
function show($l, $v) { echo $l, ": ", json_encode($v), "\n"; }
$db = new SQLite3($path);
$db->exec("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER, score REAL)");
$st = $db->prepare("INSERT INTO users (id, name, age, score) VALUES (:id, :name, :age, :score)");
foreach ([[1,'ann',31,2.5],[2,'bob',25,null],[3,"it's",40,1.25]] as $r) {
  $st->bindValue(':id', $r[0], SQLITE3_INTEGER); $st->bindValue(':name', $r[1], SQLITE3_TEXT);
  $st->bindValue(':age', $r[2], SQLITE3_INTEGER); $st->bindValue(':score', $r[3], $r[3] === null ? SQLITE3_NULL : SQLITE3_FLOAT);
  $st->execute(); $st->reset();
}
show("lastrowid", $db->lastInsertRowID());
show("changes", $db->changes());
$res = $db->query("SELECT id, name, age, score FROM users ORDER BY id");
$rows = []; while ($r = $res->fetchArray(SQLITE3_ASSOC)) $rows[] = $r; show("rows", $rows);
show("querySingle", $db->querySingle("SELECT name FROM users WHERE id = 2"));
show("count", $db->querySingle("SELECT COUNT(*) FROM users"));
$db->exec("UPDATE users SET age = age + 1 WHERE id >= 2"); show("update changes", $db->changes());
$db->exec("BEGIN"); $db->exec("DELETE FROM users WHERE id = 1"); $db->exec("ROLLBACK");
show("after rollback", $db->querySingle("SELECT COUNT(*) FROM users"));
$db->createFunction('twice', function($x) { return $x * 2; }, 1);
show("udf", $db->querySingle("SELECT twice(age) FROM users WHERE id = 1"));
$res = $db->query("SELECT name, age FROM users WHERE id = 1"); show("coltypes", [$res->columnName(0), $res->columnType(0)]);
$r = @$db->exec("SELEC nonsense"); show("bad sql", $r);
$db->close();
$pdo = new PDO("sqlite:" . $path);
$pdo->setAttribute(PDO::ATTR_ERRMODE, PDO::ERRMODE_EXCEPTION);
$s = $pdo->prepare("SELECT id, name FROM users WHERE age > ? ORDER BY id"); $s->execute([20]);
show("pdo", $s->fetchAll(PDO::FETCH_ASSOC));
$s = $pdo->query("SELECT name, age FROM users WHERE id = 1"); $m = $s->getColumnMeta(1); show("pdo meta", [$m['name'], $m['native_type'], $m['sqlite:decl_type'] ?? null, $m['table'] ?? null]);
$pdo->beginTransaction(); $pdo->exec("INSERT INTO users (id, name) VALUES (9, 'tx')"); $pdo->commit();
show("pdo tx", $pdo->query("SELECT name FROM users WHERE id = 9")->fetchColumn());
show("pdo lastid", $pdo->lastInsertId());
try { $pdo->exec("INSERT INTO users (id, name) VALUES (9, 'dup')"); } catch (PDOException $e) { show("pdo dup", $e->getCode()); }
show("pragma", $pdo->query("PRAGMA table_info(users)")->fetchAll(PDO::FETCH_NUM));
