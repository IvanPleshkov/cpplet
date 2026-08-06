# autofix — ночной автономный багофикс

Detached-контейнер (образ из `.devcontainer/`, включая egress-firewall)
клонирует репо, и в цикле: один вызов `claude -p` = один issue = один
верифицированный коммит на ветке `autofix/<дата>`, с push после каждого
фикса и комментарием в issue. Протокол — в [prompt.md](prompt.md);
жёсткие правила: только size:S/M, никакого run-std.sh, никакого
`--bless`, ветка main не трогается, issues не закрываются.

## Разовая настройка на сервере

Нужны docker и клон репо. Аутентификация — любой из двух способов:

```sh
# a) токены через env (stateless)
export CLAUDE_CODE_OAUTH_TOKEN=...   # сгенерировать: claude setup-token (на любой машине)
export GH_TOKEN=...                  # fine-grained PAT на этот репо: contents rw + issues rw

# b) разовый интерактивный логин в именованные тома
docker build -t cpplet-autofix .devcontainer
docker run -it --rm \
  -v cpplet-claude-config:/home/ubuntu/.claude \
  -v cpplet-gh-config:/home/ubuntu/.config/gh \
  cpplet-autofix bash -lc 'claude /login && gh auth login'
```

## Запуск ночи

```sh
ssh server
cd cpplet && git pull
./autofix/start-night-run.sh      # печатает имя контейнера
docker logs -f cpplet-night-...   # опционально посмотреть; Ctrl+C не останавливает ран
```

Первый прогон стоит сделать под присмотром: `MAX_ITER=1 ./autofix/start-night-run.sh`
и почитать лог целиком. Прогон всей обвязки без трат токенов: `DRY_RUN=1`.

Тюнинг через env: `MAX_ITER` (20), `MAX_HOURS` (8), `MODEL` (дефолт
подписки), `ITER_TIMEOUT_MIN` (50).

## Остановка

- Штатно сам: пустая очередь, дедлайн, лимит итераций — или две
  подряд неудачные итерации (так обычно выглядит упор в лимит
  подписки; авто-ожидания сброса окна нет).
- Руками: `docker stop cpplet-night-<дата>`. Уже запушенные фиксы не
  теряются; недоделанная итерация пропадает (и ладно).

## Утром

```sh
git fetch
git log --oneline origin/autofix/<дата>          # что нафикшено
git diff main...origin/autofix/<дата>            # прочитать диффы
# устроило → merge в main; нет → cherry-pick хорошее, остальное в issue-комментарии
docker rm cpplet-night-<дата>                    # прибрать контейнер
```

Каждый коммит ссылается на issue (`#N`), на issue висит комментарий
«pending review» — закрывать issue руками после мержа.
