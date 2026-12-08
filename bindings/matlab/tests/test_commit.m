function test_commit()
%TEST_COMMIT  The commit model: autocommit, frame blocks, the play flush, and raw semantics.
%
%   Every assertion here is about a RENDERED difference, not about a flag. A source that moved
%   has to land on different speakers, or the auto-commit did nothing and a test that only
%   checked `pending` would have passed anyway.

C = bwa.Const;
SR = 48000;
BLK = 256;

% ---- autocommit on: a set with no explicit commit is rendered ---------------------------------
e = bwa.Engine('profile', C.PROFILE_CAVE, 'sink', C.SINK_MANUAL, 'sample_rate', SR, ...
               'block_size', BLK);
c1 = onCleanup(@() e.close());
spk = e.speakers;
negx = spk(:,1) < -0.5;
posx = spk(:,1) > 0.5;

s = e.createPushSource();
s.setPos(-2, 1.5, 0);
e.listener.setPose(0, 1.5, 0, 0, 0, 0, 1);
e.start();

tcheck('autocommit is on by default', e.autocommit);
tcheck('nothing is pending after an auto-committed write', ~e.pending);

left = settle(e, s, BLK);
tcheck('a -x source loads the -x speakers', sum(left(negx)) > sum(left(posx)));

s.setPos(2, 1.5, 0);           % no explicit commit
right = settle(e, s, BLK);
tcheck('a move with no explicit commit is rendered', sum(right(posx)) > sum(right(negx)), ...
       sprintf('%.4f against %.4f', sum(right(posx)), sum(right(negx))));

% ---- beginFrame/endFrame defers ---------------------------------------------------------------
e.beginFrame();
s.setPos(-2, 1.5, 0);
tcheck('a write inside a frame block is pending', e.pending);
inside = settle(e, s, BLK);
tcheck('a deferred write is NOT rendered before the block ends', ...
       sum(inside(posx)) > sum(inside(negx)));
e.endFrame();
tcheck('endFrame commits', ~e.pending);
after = settle(e, s, BLK);
tcheck('the deferred write lands at endFrame', sum(after(negx)) > sum(after(posx)));

% Nesting commits once, at the outermost exit.
e.beginFrame();
e.beginFrame();
s.setPos(2, 1.5, 0);
e.endFrame();
tcheck('an inner endFrame does not commit', e.pending);
e.endFrame();
tcheck('the outermost endFrame commits', ~e.pending);

% ---- the cleanup-object form ------------------------------------------------------------------
frameHelper(e, s);
tcheck('the frame cleanup object commits when it is cleared', ~e.pending);
back = settle(e, s, BLK);
tcheck('the cleanup-object frame landed its write', sum(back(negx)) > sum(back(posx)));

% ---- a play call flushes a pending write ------------------------------------------------------
% "set the position, play it" must never render the first block at the old position, even inside
% a frame block.
e.beginFrame();
s.setPos(2, 1.5, 0);
tcheck('pending before the play', e.pending);
src = e.createSource();
src.play(uint64(0));            % an invalid sound: the flush is what is under test, not the play
tcheck('a play flushes the pending write', ~e.pending);
e.endFrame();

% ---- autocommit off: nothing commits but commit() ----------------------------------------------
e.autocommit = false;
s.setPos(-2, 1.5, 0);
tcheck('with autocommit off a write stays pending', e.pending);
stale = settle(e, s, BLK);
tcheck('with autocommit off the write is not rendered', sum(stale(posx)) > sum(stale(negx)));
e.beginFrame();
e.endFrame();
tcheck('with autocommit off a frame block commits nothing', e.pending);
e.commit();
tcheck('an explicit commit lands it', ~e.pending);
landed = settle(e, s, BLK);
tcheck('the explicitly committed write is rendered', sum(landed(negx)) > sum(landed(posx)));

% ---- the listener pose is commit-gated the same way --------------------------------------------
e.autocommit = true;
e.listener.setPose(0, 1.5, 0, 0, 0, 0, 1);
tcheck('a pose write auto-commits', ~e.pending);
[p, q] = e.listener.pose();
tcheck('the pose reads back', numel(p) == 3 && numel(q) == 4);
tcheck('the pose is what was written', abs(double(p(2)) - 1.5) < 1e-5);

% extra listeners are commit-gated too, and [] restores single-listener panning.
e.listener.setExtra(single([1 1.5 1; -1 1.5 -1]));
tcheck('extra listeners auto-commit', ~e.pending);
e.listener.setExtra([]);
tcheck('clearing extra listeners auto-commits', ~e.pending);

% ---- a commit with a time (bwa_commit_stamped) --------------------------------------------------
% The time schedules nothing: whatever it says, the write lands at the next block. Which C call
% ran cannot be read off a render here (only the Doppler target hears the time, and the C suite
% measures that). lastStamp_ is the class's own record, a flag. The one thing that tells the two
% gateways apart from outside is that only commit_stamped rejects a time that is not a scalar,
% so that is the pin: a commit(t) that dropped its time and made the plain call would not throw.
e.autocommit = false;
s.setPos(2, 1.5, 0);
e.commit(3600);                 % an hour ahead
tcheck('a commit with a time is not pending', ~e.pending);
tcheck('a commit with a time records its time', isequal(e.lastStamp_, 3600));
threw = false; id = '';
try
    e.commit([1 2]);
catch err
    threw = true; id = err.identifier;
end
tcheck('a commit with a time is the commit_stamped call (it rejects a time that is not a scalar)', ...
       threw && strcmp(id, 'bwa:usage'), id);
ahead = settle(e, s, BLK);
tcheck('a commit with a time an hour ahead lands now', sum(ahead(posx)) > sum(ahead(negx)));
s.setPos(-2, 1.5, 0);
e.commit(NaN);
nanned = settle(e, s, BLK);
tcheck('a commit with a time that is not finite still lands', sum(nanned(negx)) > sum(nanned(posx)));
e.commit();
tcheck('a commit with no time is the plain call', isempty(e.lastStamp_));

e.autocommit = true;
e.beginFrame(12.5);
s.setPos(2, 1.5, 0);
e.endFrame();
tcheck('a timed frame block commits with its time', isequal(e.lastStamp_, 12.5) && ~e.pending);
framed = settle(e, s, BLK);
tcheck('a timed frame block lands its write', sum(framed(posx)) > sum(framed(negx)));
s.setPos(-2, 1.5, 0);           % autocommitted, outside any block
tcheck('the block''s time does not outlive the block', isempty(e.lastStamp_));
e.beginFrame();
s.setPos(2, 1.5, 0);
e.endFrame();
tcheck('an untimed frame block is a plain commit', isempty(e.lastStamp_));
e.beginFrame(1.0);
e.beginFrame(2.0);
s.setPos(2, 1.5, 0);
e.endFrame();
e.endFrame();
tcheck('nested frame blocks use the outermost time', isequal(e.lastStamp_, 1.0));
timedFrameHelper(e, s, 44.0);
tcheck('the cleanup-object frame takes a time', isequal(e.lastStamp_, 44.0) && ~e.pending);

% the raw layer: one more argument than 'commit', and a double all the way down
bwa_mex('source_set_pos', e.handle(), s.handle, 2, 1.5, 0);
bwa_mex('commit_stamped', e.handle(), 100000.25);
rawed = settle(e, s, BLK);
tcheck('a raw stamped commit lands', sum(rawed(posx)) > sum(rawed(negx)));
threw = false;
try
    bwa_mex('commit_stamped', e.handle());
catch
    threw = true;
end
tcheck('the raw stamped commit needs its time', threw);
end

function timedFrameHelper(e, s, t)
c = e.frame(t); %#ok<NASGU>
s.setPos(-2, 1.5, 0);
end

function frameHelper(e, s)
% The documented cleanup-object form. The object goes out of scope when this function returns,
% which is the commit point.
c = e.frame(); %#ok<NASGU>
s.setPos(-2, 1.5, 0);
end

function peaks = settle(e, s, BLK)
% Render enough blocks for the gain ramps to settle, then measure. Gains ramp rather than jump
% (the engine's fourth invariant), so one block after a move is a mixture of both positions.
for k = 1:12
    s.push(single(0.5 * ones(BLK, 1)));
    e.render_block();
end
peaks = double(e.bus_levels);
end
